// SPDX-License-Identifier: GPL-3.0-only
#include "temp_directory.hpp"
#include <libft8/libft8.hpp>
#include <algorithm>
#include <atomic>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace std::chrono;
using namespace std::chrono_literals;

namespace ft8::detail {
struct ReplayClock {
    std::atomic<std::int64_t> elapsed_ms{0};
    const Time origin;

    std::unique_ptr<Transceiver> make(Config config)
    {
        return std::unique_ptr<Transceiver>(new Transceiver(std::move(config), [this] {
            const auto elapsed = milliseconds(elapsed_ms.load());
            return std::pair{origin + elapsed, steady_clock::time_point(elapsed)};
        }));
    }

    void advance(Time now)
    {
        const auto step = duration_cast<milliseconds>(now - origin).count();
        if (step < elapsed_ms.load()) throw std::runtime_error("Replay went backwards");
        elapsed_ms.store(step);
    }
};
} // namespace ft8::detail

namespace {
using Type = ft8::Command::Type;
using EventType = ft8::Event::Type;

void check(bool good, std::string message)
{
    if (!good) throw std::runtime_error(std::move(message));
}

struct Replay {
    TempDirectory temp;
    ft8::detail::ReplayClock clock;
    const ft8::Mode mode;
    const milliseconds period;
    const milliseconds nominal;
    const milliseconds late;
    const milliseconds lead;
    std::unique_ptr<ft8::Transceiver> engine;
    std::vector<ft8::Event> events;

    explicit Replay(ft8::Mode requested, std::string own = "K1ABC",
                    std::filesystem::path log = {}, ft8::Time start = ft8::Time(12h),
                    milliseconds ptt_lead = 120ms, bool satellite = false)
        : clock{.origin = start}, mode(requested), period(ft8::slot_duration(mode)),
          nominal(mode == ft8::Mode::FT4 ? 300ms : 500ms),
          late(mode == ft8::Mode::FT4 ? 100ms : 180ms), lead(ptt_lead)
    {
        ft8::Config config;
        config.callsign = std::move(own);
        config.locator = "FN42";
        config.mode = mode;
        config.decode = {600, 2600, 2};
        config.ptt_lead_ms = static_cast<int>(lead.count());
        config.dial_frequency_hz = 14074000;
        if (satellite) {
            config.prop_mode = "SAT";
            config.sat_name = "QO-100";
            config.rx_dial_frequency_hz = 10489540000;
        }
        config.adif_log_path = log.empty() ? temp.path / "qso.adi" : std::move(log);
        engine = clock.make(config);
    }

    ft8::Time slot(int number) const { return clock.origin + number * period; }

    void cmd(Type type) { check(engine->command(ft8::Command{type}), "command queue rejected"); }

    void arm()
    {
        cmd(Type::ArmTx);
        await_event([](const auto& e) { return e.type == EventType::StateChanged && e.armed; }, "Arm");
    }

    ft8::Event set_auto(ft8::AutoMode mode)
    {
        ft8::Command command{Type::SetAuto};
        command.automatic = mode;
        check(engine->command(command), "enqueue auto-mode change");
        return await_event([&](const auto& e) {
            return e.type == EventType::StateChanged && e.automatic == mode;
        }, "auto-mode change");
    }

    template<class Predicate>
    ft8::Event await_event(Predicate predicate, const std::string& description)
    {
        const auto deadline = steady_clock::now() + 2s;
        do {
            auto pending = engine->take_events();
            for (auto& e : pending) {
                if ((e.type == EventType::Radio || e.type == EventType::CommandRejected) && !predicate(e))
                    throw std::runtime_error("Engine rejected " + description + ": " + e.detail);
                events.push_back(std::move(e));
            }
            const auto match = std::find_if(events.begin(), events.end(), predicate);
            if (match != events.end()) {
                auto result = std::move(*match);
                events.erase(events.begin(), std::next(match));
                return result;
            }
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < deadline);
        throw std::runtime_error("Timed out waiting for " + description);
    }

    ft8::Playback await_tx(int number, ft8::Kind kind, bool retry = false)
    {
        clock.advance(slot(number) + nominal - lead + 5ms + (retry ? late - 15ms : 0ms));
        return take_tx(number, kind);
    }

    ft8::Playback take_tx(int number, ft8::Kind kind)
    {
        const auto origin = slot(number);
        const auto deadline = steady_clock::now() + 2s;
        do {
            for (const auto& action : engine->take_radio_actions()) {
                if (action.type == ft8::RadioAction::Type::Transmit) {
                    check(action.tx.slot == origin, "Transmission missed the next slot");
                    check(action.tx.frame->message.kind == kind,
                          "Unexpected TX: " + action.tx.frame->message.text);
                    return action.tx;
                }
            }
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < deadline);
        throw std::runtime_error("No transmit action for slot " + std::to_string(number));
    }

    ft8::Message tx(int number, ft8::Kind kind, bool retry = false)
    {
        const auto action = await_tx(number, kind, retry);
        complete_tx(action);
        return action.frame->message;
    }

    void start_tx(const ft8::Playback& action)
    {
        const auto first_audio = std::max(action.audio_start, clock.origin + milliseconds(clock.elapsed_ms.load()));
        clock.advance(first_audio);
        check(engine->report_radio({action.id, ft8::RadioReport::Status::Started,
                                   first_audio, {}}), "TX start report");
        await_event([&](const auto& row) { return row.type == EventType::Tx && row.utc == action.slot; }, "Start TX");
    }

    ft8::Event complete_tx(const ft8::Playback& action)
    {
        start_tx(action);
        return finish_tx(action);
    }

    ft8::Event finish_tx(const ft8::Playback& action)
    {
        clock.advance(action.audio_end);
        check(engine->report_radio({action.id, ft8::RadioReport::Status::Completed, {}, {}}), "TX completion report");
        const auto kind = action.frame->message.kind;
        const auto completion = await_event([&](const auto& row) {
            if (kind == ft8::Kind::Text) return row.type == EventType::FreeTextFinished;
            return row.type == EventType::StateChanged || row.type == EventType::Finished;
        }, "Complete TX");
        if (kind == ft8::Kind::SignOff || kind == ft8::Kind::Text)
            check(completion.outcome == ft8::Outcome::Completed, "Missing transmission completion");
        return completion;
    }

    ft8::Decode rx(int number, std::string_view message, std::string_view second = {}, int frequency_hz = 1500)
    {
        const auto wave = ft8::encode(mode, message, frequency_hz);
        std::vector<ft8::Sample> pcm(ft8::sample_index(ft8::Time(period)));
        auto signal_start = pcm.begin() + ft8::sample_index(ft8::Time(nominal));
        std::copy(wave.samples.begin(), wave.samples.end(), signal_start);
        if (!second.empty()) {
            const auto other = ft8::encode(mode, second, 1950);
            std::transform(wave.samples.begin(), wave.samples.end(), other.samples.begin(), signal_start,
                [](ft8::Sample a, ft8::Sample b) { return static_cast<ft8::Sample>((a + b) / 2); });
        }
        const auto origin = slot(number);
        const auto cutoff = mode == ft8::Mode::FT4 ? 6048ms : 11808ms;
        clock.advance(origin + cutoff);
        const auto begin = ft8::sample_index(origin);
        const auto cutoff_samples = ft8::sample_index(ft8::Time(cutoff));
        for (std::int64_t start = 0; start < cutoff_samples; start += ft8::sample_rate) {
            const auto count = std::min<std::int64_t>(ft8::sample_rate, cutoff_samples - start);
            check(engine->submit_audio(begin + start, std::span(pcm).subspan(start, count)), "PCM input rejected");
        }
        const auto received = await_event([&](const auto& row) {
            return row.rx && row.rx->slot == origin &&
                   (row.rx->message.text == message || (!second.empty() && row.rx->message.text == second));
        }, std::string(message));
        check(received.rx->pass == (mode == ft8::Mode::FT4 ? 21 : 41), "Missing early RX decode");
        if (mode == ft8::Mode::FT8) {
            clock.advance(origin + 14400ms);
            for (std::int64_t start = cutoff_samples; start < 172800; start += ft8::sample_rate) {
                const auto count = std::min<std::int64_t>(ft8::sample_rate, 172800 - start);
                check(engine->submit_audio(begin + start, std::span(pcm).subspan(start, count)), "PCM tail rejected");
            }
        }
        if (!second.empty()) {
            const auto remaining = received.rx->message.text == message ? second : message;
            await_event([&](const auto& row) {
                return row.rx && row.rx->slot == origin && row.rx->message.text == remaining;
            }, std::string(remaining));
        }
        return *received.rx;
    }

    void finished(ft8::Outcome outcome)
    {
        const auto at_end = await_event([](const auto& e) {
            return e.type == EventType::Finished;
        }, "QSO result");
        check(at_end.outcome == outcome, "Unexpected QSO outcome: " + at_end.detail);
    }
};

void calling(ft8::Mode mode, bool receives_report)
{
    Replay run(mode);
    run.arm();
    run.set_auto(ft8::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8::State::CallingCQ; }, "CQ state");
    run.tx(0, ft8::Kind::CQ);
    const auto received = run.rx(1, receives_report ? "K1ABC W9XYZ -12" : "K1ABC W9XYZ EN50");
    const auto reply = run.tx(2, receives_report ? ft8::Kind::RogerReport : ft8::Kind::Report);
    const auto sent_report = reply.value.substr(receives_report ? 1 : 0);
    check(reply.destination == "W9XYZ" && std::stoi(sent_report) == std::clamp(received.snr_db, -26, 49),
          "CQ reply must address the caller and report the received SNR");
    if (receives_report) {
        run.rx(3, "K1ABC W9XYZ RR73");
        run.tx(4, ft8::Kind::SignOff);
    } else {
        run.rx(3, "K1ABC W9XYZ R-12");
        run.tx(4, ft8::Kind::RR73);
        run.rx(5, "K1ABC W9XYZ 73");
        run.finished(ft8::Outcome::Completed);
    }
    run.await_event([](const auto& e) { return e.type == EventType::LogSaved; }, "CQ QSO logged");
    std::ifstream input(run.temp.path / "qso.adi");
    const std::string adif{std::istreambuf_iterator<char>(input), {}};
    check(adif.find(mode == ft8::Mode::FT4 ? "<TIME_ON:6>120007" : "<TIME_ON:6>120015") != std::string::npos,
          "CQ QSO must start at the caller's RX slot");
    check(adif.find("<RST_SENT:3>" + sent_report) != std::string::npos &&
          adif.find("<RST_RCVD:3>-12") != std::string::npos, "Missing CQ QSO reports");
    check((adif.find("<GRIDSQUARE:4>EN50") != std::string::npos) == !receives_report,
          "CQ QSO must log a locator only when received");
}

void answering(ft8::Mode mode)
{
    Replay run(mode);
    run.arm();
    ft8::Command automatic{Type::SetAuto};
    automatic.automatic = ft8::AutoMode::AnswerCQ;
    check(run.engine->command(automatic), "auto-answer queue");
    run.await_event([](const auto& e) { return e.automatic == ft8::AutoMode::AnswerCQ; }, "auto-answer state");
    const auto peer = run.rx(0, "CQ W9XYZ EN50", "CQ N0ABC EM00").message.source;
    check(run.tx(1, ft8::Kind::Locator).destination == peer, "Answer must go to the first decoded CQ");
    const int frequency_hz = peer == "W9XYZ" ? 1500 : 1950;
    run.rx(2, "K1ABC " + peer + " -10", {}, frequency_hz);
    run.tx(3, ft8::Kind::RogerReport);
    run.rx(4, "K1ABC " + peer + " RR73", {}, frequency_hz);
    run.tx(5, ft8::Kind::SignOff);
}

void free_text(ft8::Mode mode)
{
    Replay run(mode);
    const auto rejected = [&](std::string_view reason) {
        const auto event = run.await_event([](const auto& e) { return e.type == EventType::CommandRejected; }, "rejection");
        check(event.detail.find(reason) != std::string::npos, "Unexpected free-text rejection: " + event.detail);
    };
    check(run.engine->send_free_text("TEST"), "enqueue unarmed text");
    rejected("Enable TX");
    run.arm();
    check(run.engine->send_free_text("ABCDEFGHIJKLMN"), "enqueue oversized text");
    rejected("13 characters");
    check(run.engine->send_free_text("TEST!"), "enqueue unsupported character");
    rejected("allows A-Z");
    check(run.engine->send_free_text("  dj0abr dl1abc  "), "enqueue free text");
    run.await_event([](const auto& e) { return e.state == ft8::State::SendingFreeText; }, "free text scheduled");
    check(run.engine->send_free_text("ANOTHER"), "enqueue additional text");
    rejected("already active");

    const auto action = run.await_tx(1, ft8::Kind::Text);
    check(action.frame->message.text == "DJ0ABR DL1ABC", "Wrong text on transmit");
    run.complete_tx(action);
    std::vector<ft8::Sample> pcm(ft8::sample_index(ft8::Time(run.period)));
    std::copy(action.frame->samples.begin(), action.frame->samples.end(),
              pcm.begin() + ft8::sample_index(ft8::Time(run.nominal)));
    const auto decoded = ft8::decode(mode, pcm, {600, 2600, 2});
    check(std::any_of(decoded.begin(), decoded.end(), [](const auto& row) {
        return row.message.kind == ft8::Kind::Text && row.message.text == "DJ0ABR DL1ABC" &&
               row.message.source.empty() && row.message.destination.empty();
    }), "Type 0.0 reinterpreted as a direct call");

    run.clock.advance(run.slot(2) + 1s);
    check(run.engine->take_radio_actions().empty(), "Free text must not repeat");
    check(run.engine->send_free_text("STOP  73/+-.?"), "enqueue another text");
    run.await_event([](const auto& e) { return e.state == ft8::State::SendingFreeText; }, "second free text scheduled");
    const auto cancel = run.await_tx(3, ft8::Kind::Text);
    check(cancel.frame->message.text == "STOP  73/+-.?", "Spacing or punctuation was lost");
    run.cmd(Type::Abort);
    const auto aborted = run.await_event([](const auto& e) { return e.type == EventType::FreeTextFinished; }, "aborted text");
    check(aborted.outcome == ft8::Outcome::Aborted, "Free text did not abort");
    const auto actions = run.engine->take_radio_actions();
    check(actions.size() == 1 && actions.front().type == ft8::RadioAction::Type::Cancel &&
          actions.front().tx.id == cancel.id, "Missing radio cancel");
    run.engine.reset();
    check(!std::filesystem::exists(run.temp.path / "qso.adi"), "Free text must not enter the QSO log");
}

void decode_transmit_slot()
{
    Replay run(ft8::Mode::FT4);
    run.engine->set_decode_during_tx(true);
    run.arm();
    run.set_auto(ft8::AutoMode::AnswerCQ);
    check(run.engine->send_free_text("TNX 73"), "enqueue full-duplex test transmission");
    run.await_event([](const auto& event) {
        return event.state == ft8::State::SendingFreeText;
    }, "full-duplex test transmission scheduled");
    run.tx(1, ft8::Kind::Text);

    // FT4 delivers its decode after the one-shot transmission has completed.
    run.rx(1, "TNX 73", "CQ W9XYZ EN50");
    ft8::Command tune{Type::SetTxFrequency};
    tune.tx_hz = 1500;
    tune.request_id = 19;
    check(run.engine->command(tune), "enqueue idle TX frequency change");
    run.await_event([](const auto& event) {
        return event.type == EventType::CommandApplied && event.request_id == 19;
    }, "idle after decoding the transmit slot");
    check(!run.engine->take_events_with_timing().second, "Auto CQ reply from a local transmit slot");
}

void direct_answer(ft8::Mode mode, std::string_view incoming, bool has_report)
{
    Replay run(mode, "DJ0ABR");
    run.arm();
    ft8::Command set{Type::SetAuto};
    set.automatic = ft8::AutoMode::AnswerCQ;
    check(run.engine->command(set), "enable direct auto-answer");
    run.await_event([](const auto& e) { return e.automatic == ft8::AutoMode::AnswerCQ; }, "auto-answer");

    run.rx(0, "W9XYZ DL1ABC");
    run.rx(2, "DJ0ABR DL1ABC RR73");
    run.rx(4, incoming);
    if (has_report) {
        check(run.tx(5, ft8::Kind::RogerReport).destination == "DL1ABC", "Report reply went to wrong station");
        run.rx(6, "DJ0ABR DL1ABC RR73");
        run.tx(7, ft8::Kind::SignOff);
    } else {
        check(run.tx(5, ft8::Kind::Report).destination == "DL1ABC", "Direct call reply went to wrong station");
        run.rx(6, "DJ0ABR DL1ABC R-12");
        run.tx(7, ft8::Kind::RR73);
        run.rx(8, "DJ0ABR DL1ABC 73");
        run.finished(ft8::Outcome::Completed);
    }
}

void manual_cq(ft8::Mode mode)
{
    Replay run(mode);
    run.arm();
    ft8::Command cq{Type::CallCQ};
    cq.tx_parity = 1;
    check(run.engine->command(cq), "enqueue one CQ with odd parity");

    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8::State::CallingCQ;
    }, "manual CQ queued");
    run.clock.advance(run.slot(1) + run.nominal + run.late);
    run.await_event([](const auto& e) { return e.type == EventType::SlotMissed; }, "first manual CQ slot missed");
    const auto completion = run.complete_tx(run.await_tx(3, ft8::Kind::CQ));
    check(completion.state == ft8::State::Receiving && completion.armed &&
          completion.automatic == ft8::AutoMode::Off, "Manual CQ must return to RX after one transmission");

    const auto next = run.slot(5) + run.nominal - 115ms;
    run.clock.advance(next);
    run.cmd(Type::ArmTx);
    const auto idle = run.await_event([&](const auto& e) {
        return e.type == EventType::StateChanged && e.utc == next;
    }, "manual CQ next transmit slot");
    check(idle.state == ft8::State::Receiving && run.engine->take_radio_actions().empty(),
          "Manual CQ repeated without an answer");
}

void manual_direct_answer(ft8::Mode mode)
{
    Replay run(mode, "DJ0ABR");
    run.arm();
    run.cmd(Type::CallCQ);
    run.tx(0, ft8::Kind::CQ);

    auto selected = run.rx(1, "DJ0ABR R8LCA MO27");
    selected.snr_db = 20;
    const auto next = run.slot(2) + run.nominal - 115ms;
    run.clock.advance(next);
    run.cmd(Type::ArmTx);
    const auto idle = run.await_event([&](const auto& e) {
        return e.type == EventType::StateChanged && e.utc == next;
    }, "manual CQ response slot");
    check(idle.state == ft8::State::Receiving && run.engine->take_radio_actions().empty(),
          "A response to manual CQ must wait for operator selection");

    ft8::Command start{Type::StartQso};
    start.peer = "R8LCA";
    start.selected = std::move(selected);
    check(run.engine->command(start), "enqueue selected reply to manual CQ");

    check(run.tx(2, ft8::Kind::Report).text == "R8LCA DJ0ABR +20",
          "Manual reply must use the SNR of the selected directed call");
    run.rx(3, "DJ0ABR R8LCA R-12");
    run.tx(4, ft8::Kind::RR73);
    run.rx(5, "DJ0ABR R8LCA 73");
    run.finished(ft8::Outcome::Completed);
}

void call_from_old_decode(ft8::Mode mode)
{
    const ft8::Time received(12h + 25min + 30s);
    Replay run(mode, "DJ0ABR", {}, received);
    run.arm();
    run.clock.advance(received + 58s);

    ft8::Command start{Type::StartQso};
    start.peer = "RD4AAK";
    ft8::Decode selected;
    selected.mode = mode;
    selected.slot = received;
    selected.message = ft8::parse_message("DJ0ABR RD4AAK -05");
    selected.snr_db = -4;
    selected.frequency_hz = 1104;
    start.selected = selected;
    check(run.engine->command(start), "enqueue call from an older decode");
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8::State::WaitingForReport;
    }, "fresh exchange with the station from the old decode");

    const auto first = mode == ft8::Mode::FT4 ? 9 : 5;
    check(run.tx(first, ft8::Kind::Locator).destination == "RD4AAK",
          "Call must use the first available slot opposite to the selected decode");
}

void learn_hash(ft8::Mode mode)
{
    // An unknown hash stays unresolved until the receiver decodes a full call.
    const std::string special = mode == ft8::Mode::FT4 ? "HB9TEST2026" : "DL2026XYZ";
    const std::string standard = mode == ft8::Mode::FT4 ? "K7ZOU" : "N7QST";
    const auto start = mode == ft8::Mode::FT4 ? 3600 : 6000;
    const auto samples = ft8::sample_index(ft8::Time(ft8::slot_duration(mode)));
    const auto decode_message = [&](const ft8::Encoded& frame, std::string_view text) {
        std::vector<ft8::Sample> audio(samples);
        std::copy(frame.samples.begin(), frame.samples.end(), audio.begin() + start);
        const auto rows = ft8::decode(mode, audio, {600, 2600, 2});
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.message.text == text; });
        check(it != rows.end(), "Expected hash decode: " + std::string(text));
        return it->message;
    };

    const auto report = ft8::encode(mode, standard + " " + special + " -12");
    check(report.message.text == standard + " <" + special + "> -12", "Report must hash the special call");
    const auto unknown = decode_message(report, standard + " <...> -12");
    check(unknown.kind == ft8::Kind::Report && unknown.source.empty() && unknown.destination == standard,
          "Unknown hash hid the report or was treated as a callsign");
    const auto cq = ft8::encode(mode, "CQ " + special + " FN42");
    check(cq.message.text == "CQ " + special, "Special CQ must introduce the full call");
    decode_message(cq, cq.message.text);
    check(decode_message(report, report.message.text).source == special, "22-bit lookup did not resolve learned call");

    const auto closing = ft8::encode(mode, special + " " + standard + " 73");
    check(closing.message.text == special + " <" + standard + "> 73", "73 must use the 12-bit hash");
    const auto unknown_closing = decode_message(closing, special + " <...> 73");
    check(unknown_closing.source.empty() && unknown_closing.destination == special, "Guessed a 12-bit hash");
    const auto normal_cq = ft8::encode(mode, "CQ " + standard + " FN42");
    decode_message(normal_cq, normal_cq.message.text);
    check(decode_message(closing, closing.message.text).source == standard, "12-bit lookup did not resolve learned call");
}

void special_calling(ft8::Mode mode, const std::string& own)
{
    Replay run(mode, own);
    run.arm();
    run.set_auto(ft8::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8::State::CallingCQ; }, "special CQ");
    check(run.tx(0, ft8::Kind::CQ).text == "CQ " + own, "Special CQ transmitted a shortened call");
    run.rx(1, "<" + own + "> W9XYZ EN50");
    check(run.tx(2, ft8::Kind::Report).text.starts_with("W9XYZ <" + own + "> "), "Own special call must be hashed in a report");
    run.rx(3, "<" + own + "> W9XYZ R-12");
    check(run.tx(4, ft8::Kind::RR73).text == "<W9XYZ> " + own + " RR73", "Special CQ must sign with full call");
    run.rx(5, own + " <W9XYZ> 73");
    run.finished(ft8::Outcome::Completed);
}

void special_answering(ft8::Mode mode, const std::string& own)
{
    Replay run(mode, own);
    run.arm();
    ft8::Command automatic{Type::SetAuto};
    automatic.automatic = ft8::AutoMode::AnswerCQ;
    check(run.engine->command(automatic), "auto-answer queue");
    run.await_event([](const auto& e) { return e.automatic == ft8::AutoMode::AnswerCQ; }, "auto-answer state");
    run.rx(0, "CQ W9XYZ EN50");
    check(run.tx(1, ft8::Kind::Calls).text == "<W9XYZ> " + own, "Initial reply must advertise full special call");
    run.rx(2, "<" + own + "> W9XYZ -10");
    check(run.tx(3, ft8::Kind::RogerReport).text.starts_with("W9XYZ <" + own + "> R"), "R+report must hash the special call");
    run.rx(4, own + " <W9XYZ> RR73");
    check(run.tx(5, ft8::Kind::SignOff).text == "<W9XYZ> " + own + " 73", "Special 73 must use type 4");
}

void standard_calling_special_peer(ft8::Mode mode, const std::string& peer)
{
    Replay run(mode);
    run.arm();
    run.set_auto(ft8::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8::State::CallingCQ; }, "standard CQ");
    run.tx(0, ft8::Kind::CQ);
    run.rx(1, "<K1ABC> " + peer);
    check(run.tx(2, ft8::Kind::Report).text.starts_with("<" + peer + "> K1ABC "), "Call-only answer must elicit a report");
    run.rx(3, "K1ABC <" + peer + "> R-12");
    check(run.tx(4, ft8::Kind::RR73).text == peer + " <K1ABC> RR73", "Type-4 RR73 addressed to peer");
    run.rx(5, "<K1ABC> " + peer + " 73");
    run.finished(ft8::Outcome::Completed);
}

void dial_special_peer(ft8::Mode mode)
{
    const std::string peer = mode == ft8::Mode::FT4 ? "DL2026CQ" : "HB9TEST2025";
    Replay run(mode);
    run.arm();
    ft8::Command command{Type::StartQso};
    command.peer = peer;
    check(run.engine->command(command), "direct call queue");
    run.await_event([](const auto& e) { return e.state == ft8::State::WaitingForReport; }, "direct call state");
    check(run.tx(0, ft8::Kind::Locator).text == "<" + peer + "> K1ABC FN42", "Direct call must preserve the special call");
    run.rx(1, "K1ABC <" + peer + "> -10");
    run.tx(2, ft8::Kind::RogerReport);
}

void timeout_with_replies(ft8::Mode mode)
{
    Replay run(mode);
    run.arm();
    run.engine->set_ignore_qso_replies(true);
    ft8::Command start{Type::StartQso};
    start.peer = "W9XYZ";
    check(run.engine->command(start), "timeout test start");
    run.await_event([](const auto& e) { return e.state == ft8::State::WaitingForReport; }, "waiting for report");
    const auto initial = run.tx(0, ft8::Kind::Locator);
    for (int retry = 1; retry <= 3; ++retry) {
        run.rx(2 * retry - 1, "K1ABC W9XYZ -12");
        check(run.tx(2 * retry, ft8::Kind::Locator, true).text == initial.text,
              "A discarded reply changed the repeated message");
    }
    run.rx(7, "K1ABC W9XYZ -12");
    run.clock.advance(run.slot(8) + run.nominal);
    run.finished(ft8::Outcome::Timeout);
    check(run.engine->take_radio_actions().empty(), "Timeout test sent more than three repeats");

    // With the test switched off, a new QSO accepts reports again.
    run.engine->set_ignore_qso_replies(false);
    run.clock.advance(run.slot(8) + 1s);
    start.peer = "W6LAA";
    check(run.engine->command(start), "start after timeout test");
    run.await_event([](const auto& e) { return e.state == ft8::State::WaitingForReport; }, "waiting after timeout test");
    run.tx(9, ft8::Kind::Locator);
    run.rx(10, "K1ABC W6LAA -12");
    run.tx(11, ft8::Kind::RogerReport);
    run.engine.reset();
    check(!std::filesystem::exists(run.temp.path / "qso.adi"), "Timeout and abort must not enter the ADIF log");
}

void logged_auto_reply(ft8::Mode mode)
{
    const auto enable = [](Replay& run) {
        run.arm();
        ft8::Command set{Type::SetAuto};
        set.automatic = ft8::AutoMode::AnswerCQ;
        check(run.engine->command(set), "enable auto-answer");
        run.await_event([](const auto& e) { return e.automatic == ft8::AutoMode::AnswerCQ; }, "auto-answer");
    };

    TempDirectory temp;
    const auto path = temp.path / "shared.adi";
    {
        Replay run(mode, "K1ABC", path, ft8::Time(12h), 120ms, true);
        ft8::Command dial{Type::SetDialFrequency};
        dial.dial_frequency_hz = 2400040000;
        dial.rx_dial_frequency_hz = 10489541000;
        check(run.engine->command(dial), "set QO-100 uplink and downlink");
        enable(run);
        run.rx(0, "CQ W9XYZ EN50");
        run.tx(1, ft8::Kind::Locator);
        run.rx(2, "K1ABC W9XYZ -10");
        run.tx(3, ft8::Kind::RogerReport);
        run.rx(4, "K1ABC W9XYZ RR73");
        run.tx(5, ft8::Kind::SignOff);
        const auto saved = run.await_event([](const auto& e) { return e.type == EventType::LogSaved; }, "ADIF save");
        check(saved.peer == "W9XYZ", "Logged the wrong station");
        std::ifstream input(path);
        const std::string adif{std::istreambuf_iterator<char>(input), {}};
        check(adif.find("<CALL:5>W9XYZ") != std::string::npos &&
              adif.find("<FREQ:11>2400.040000<BAND:4>13cm<FREQ_RX:12>10489.541000<BAND_RX:3>3cm") != std::string::npos &&
              adif.find("<PROP_MODE:3>SAT<SAT_NAME:6>QO-100") != std::string::npos &&
              adif.find("<GRIDSQUARE:4>EN50") != std::string::npos &&
              adif.find("<RST_RCVD:3>-10") != std::string::npos, "ADIF lacks actual QSO data");

        const auto recent = run.rx(6, "CQ W9XYZ EN50", "CQ W6LAA DM04");
        check(recent.message.source == "W9XYZ" && recent.worked_recently == true, "Recent CQ must be marked");
        check(run.tx(7, ft8::Kind::Locator).destination == "W6LAA", "Must skip the recent call within the same slot");
    }
    {
        Replay restarted(mode, "K1ABC", path, ft8::Time(13h));
        enable(restarted);
        check(restarted.rx(0, "CQ W9XYZ EN50", "CQ W6LAA DM04").message.source == "W9XYZ", "Expected recent call first after restart");
        check(restarted.tx(1, ft8::Kind::Locator).destination == "W6LAA", "Must skip logged station after restart");
    }
    {
        Replay directed(mode, "K1ABC", path, ft8::Time(13h));
        enable(directed);
        directed.rx(0, "K1ABC W9XYZ");
        check(directed.tx(1, ft8::Kind::Report).destination == "W9XYZ",
              "The CQ history filter must allow a direct call");
    }
    {
        Replay aged(mode, "K1ABC", path, ft8::Time(12h + days(4)));
        enable(aged);
        aged.rx(0, "CQ W9XYZ EN50");
        check(aged.tx(1, ft8::Kind::Locator).destination == "W9XYZ", "Station should be eligible again after 72 hours");
    }
    {
        Replay manual(mode, "K1ABC", path, ft8::Time(13h));
        manual.arm();
        ft8::Command start{Type::StartQso};
        start.peer = "W9XYZ";
        check(manual.engine->command(start), "manual call");
        manual.await_event([](const auto& e) { return e.state == ft8::State::WaitingForReport; }, "manually called partner");
        check(manual.tx(0, ft8::Kind::Locator).destination == "W9XYZ", "Log filter must apply only to auto-answer");
    }
}

ft8::Decode late_ft8_rx(Replay& run, int number, std::string_view message, milliseconds arrival)
{
    const auto origin = run.slot(number);
    const auto wave = ft8::encode(run.mode, message, 1500);
    constexpr std::size_t final_cutoff = 172800;
    std::vector<ft8::Sample> pcm(final_cutoff);
    std::copy(wave.samples.begin(), wave.samples.end(),
              pcm.begin() + ft8::sample_index(ft8::Time(run.nominal)));

    run.clock.advance(run.slot(number + 1) + arrival);
    const auto begin = ft8::sample_index(origin);
    for (std::size_t offset = 0; offset < pcm.size(); offset += ft8::sample_rate) {
        const auto count = std::min<std::size_t>(ft8::sample_rate, pcm.size() - offset);
        check(run.engine->submit_audio(begin + offset, std::span(pcm).subspan(offset, count)),
              "late PCM input rejected");
    }
    const auto row = run.await_event([&](const auto& e) {
        return e.rx && e.utc == origin && e.rx->message.text == message;
    }, std::string(message));
    check(row.rx->pass == 50, "late message should have been decoded in the final pass");
    return *row.rx;
}

ft8::Playback take_late_ft8_reply(Replay& run, int number, ft8::Kind kind, milliseconds arrival = 700ms)
{
    run.clock.advance(run.slot(number) + arrival + 20ms);
    const auto reply = run.take_tx(number, kind);
    check(reply.audio_start > run.slot(number) + run.nominal + run.late, "must move the waveform after a late decode");
    check(reply.latest_audio_start <= run.slot(number) + run.nominal + 1s && reply.ptt_deadline <= run.slot(number + 1),
          "late reply must stay in its own slot and within the allowed delay");
    check(ft8::playback_offset(reply, reply.audio_start) == 0 &&
          ft8::sample_index(ft8::Time(reply.audio_end - reply.audio_start)) ==
              static_cast<std::int64_t>(reply.frame->samples.size()), "late reply must preserve the full waveform");
    return reply;
}

void late_ft8_auto_answer(std::string_view message, ft8::Kind kind, ft8::State state)
{
    Replay run(ft8::Mode::FT8, "K1ABC", {}, ft8::Time(12h), 280ms);
    run.arm();
    run.set_auto(ft8::AutoMode::AnswerCQ);

    constexpr auto arrival = 800ms;
    late_ft8_rx(run, 0, message, arrival);
    run.await_event([&](const auto& e) {
        return e.type == EventType::StateChanged && e.state == state;
    }, "automatic reply to a late FT8 decode");
    const auto reply = take_late_ft8_reply(run, 1, kind, arrival);
    check(reply.frame->message.destination == "W9XYZ", "late automatic reply selected the wrong station");
    run.complete_tx(reply);
}

void late_ft8_report()
{
    Replay run(ft8::Mode::FT8);
    run.arm();
    ft8::Command start(Type::StartQso);
    start.peer = "W9XYZ";
    check(run.engine->command(start), "late report QSO queue");
    run.await_event([](const auto& e) { return e.state == ft8::State::WaitingForReport; }, "initial QSO state");
    run.tx(0, ft8::Kind::Locator);

    // The complete receive slot reaches the decoder after the immediate TX window.
    late_ft8_rx(run, 1, "K1ABC W9XYZ -12", 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8::State::WaitingForAcknowledgment;
    }, "late report advancing to acknowledgment");
    const auto response = take_late_ft8_reply(run, 2, ft8::Kind::RogerReport);
    check(response.frame->message.destination == "W9XYZ", "late response addressed to the wrong station");
    run.complete_tx(response);
}

void ft8_start_r_report(Replay& run)
{
    run.arm();
    ft8::Command start(Type::StartQso);
    start.peer = "RV3DBK";
    ft8::Decode selected;
    selected.mode = ft8::Mode::FT8;
    selected.slot = run.slot(0);
    selected.message = ft8::parse_message("DJ0ABR RV3DBK -01");
    selected.snr_db = -5;
    selected.frequency_hz = 1500;
    start.selected = selected;
    check(run.engine->command(start), "R-report QSO queue");
    check(run.tx(1, ft8::Kind::RogerReport).text == "RV3DBK DJ0ABR R-05", "R-report sent to wrong station");
}

void ft8_ack_replaces_retry()
{
    Replay run(ft8::Mode::FT8, "DJ0ABR");
    ft8_start_r_report(run);

    // The first RX slot yields no decode and the immediate repeat is skipped.
    // The peer repeats RR73 in the following RX slot while a retry is pending.
    run.rx(4, "DJ0ABR RV3DBK RR73");
    check(run.tx(5, ft8::Kind::SignOff).text == "RV3DBK DJ0ABR 73", "77-bit sign-off after repeated RR73");
}

void ft8_late_ack_same_slot()
{
    Replay run(ft8::Mode::FT8, "DJ0ABR");
    ft8_start_r_report(run);

    late_ft8_rx(run, 2, "DJ0ABR RV3DBK RR73", 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8::State::Closing;
    }, "late RR73 advancing to sign-off");
    run.complete_tx(take_late_ft8_reply(run, 3, ft8::Kind::SignOff));
}

void ft8_ack_during_retry()
{
    Replay run(ft8::Mode::FT8, "DJ0ABR");
    ft8_start_r_report(run);
    const auto repeat = run.await_tx(5, ft8::Kind::RogerReport);
    run.start_tx(repeat);

    late_ft8_rx(run, 4, "DJ0ABR RV3DBK RR73", 550ms);
    check(run.engine->take_radio_actions().empty(), "do not overlap the started R-report");
    run.finish_tx(repeat);
    check(run.tx(7, ft8::Kind::SignOff).text == "RV3DBK DJ0ABR 73", "late acknowledgment must survive the retry");
}

void late_ft8_cq_exchange()
{
    Replay run(ft8::Mode::FT8);
    run.arm();
    run.set_auto(ft8::AutoMode::CallCQ);
    run.tx(0, ft8::Kind::CQ);

    // The response to CQ appears in the next RX slot after a planned retry missed its window.
    late_ft8_rx(run, 3, "K1ABC W9XYZ EN50", 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8::State::WaitingForRogerReport;
    }, "late CQ response selecting a QSO partner");
    const auto report = take_late_ft8_reply(run, 4, ft8::Kind::Report);
    check(report.frame->message.destination == "W9XYZ", "late CQ response must replace CQ retry");
    run.complete_tx(report);

    late_ft8_rx(run, 5, "K1ABC W9XYZ R-12", 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8::State::Closing;
    }, "late R+report advancing to RR73");
    run.complete_tx(take_late_ft8_reply(run, 6, ft8::Kind::RR73));
    late_ft8_rx(run, 7, "K1ABC W9XYZ 73", 700ms);
    run.finished(ft8::Outcome::Completed);
}

void timeout()
{
    Replay run(ft8::Mode::FT4);
    run.arm();
    run.set_auto(ft8::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8::State::CallingCQ; }, "CQ state");
    run.tx(0, ft8::Kind::CQ);
    for (const auto number : {2, 4, 6}) run.tx(number, ft8::Kind::CQ, true);
    run.clock.advance(run.slot(8) + 300ms);
    run.finished(ft8::Outcome::Timeout);
    check(run.engine->take_radio_actions().empty(), "Unexpected fourth retry");
    run.tx(9, ft8::Kind::CQ);
    const auto idle = run.set_auto(ft8::AutoMode::Off);
    check(idle.state == ft8::State::Receiving && idle.armed,
          "Disabling automatic CQ must stop a pending retry and preserve TX authorization");
}

void cq_timing(ft8::Mode mode)
{
    Replay run(mode);
    const auto await_timing = [&](std::optional<ft8::TxTiming> expected, const char* description) {
        const auto deadline = steady_clock::now() + 2s;
        do {
            auto [pending, timing] = run.engine->take_events_with_timing();
            for (auto& event : pending) {
                check(event.type != EventType::Radio && event.type != EventType::CommandRejected,
                      event.detail);
                run.events.push_back(std::move(event));
            }
            if (timing == expected) return;
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < deadline);
        throw std::runtime_error(description);
    };

    run.arm();
    await_timing(std::nullopt, "No TX timing when armed and idle");
    run.set_auto(ft8::AutoMode::CallCQ);
    await_timing(ft8::TxTiming{run.slot(0) + run.nominal, true}, "Initial CQ is planned");
    const auto tx = run.await_tx(0, ft8::Kind::CQ);
    await_timing(ft8::TxTiming{tx.audio_start, true}, "Handoff preserves the planned audio start");
    run.start_tx(tx);
    await_timing(std::nullopt, "No countdown while on air");
    run.finish_tx(tx);
    await_timing(ft8::TxTiming{run.slot(2) + run.nominal, false}, "Earliest CQ retry while decoding");

    const bool ft8 = mode == ft8::Mode::FT8;
    run.clock.advance(run.slot(2) + (ft8 ? 1120ms : run.nominal + run.late - run.lead - 10ms));
    await_timing(ft8::TxTiming{run.slot(ft8 ? 4 : 2) + run.nominal, true},
                 "Planned CQ retry follows the scheduler after the decode deadline");
    run.cmd(Type::Abort);
    run.finished(ft8::Outcome::Aborted);
    await_timing(std::nullopt, "Abort clears the countdown");
}
} // namespace

int main()
try {
    for (auto mode : {ft8::Mode::FT4, ft8::Mode::FT8}) {
        manual_cq(mode);
        cq_timing(mode);
        calling(mode, false);
        calling(mode, true);
        answering(mode);
        direct_answer(mode, "DJ0ABR DL1ABC", false);
        direct_answer(mode, "DJ0ABR DL1ABC JO43", false);
        direct_answer(mode, "DJ0ABR DL1ABC -12", true);
        manual_direct_answer(mode);
        call_from_old_decode(mode);
        free_text(mode);
        std::cout << "FT" << static_cast<int>(mode) << " one-slot free text passed\n";
        std::cout << "FT" << static_cast<int>(mode) << " directed calls passed\n";
        std::cout << "FT" << static_cast<int>(mode) << " calling and answering the first of two CQs in the next slots passed\n";
        learn_hash(mode);
        const std::string special = mode == ft8::Mode::FT4 ? "PJ4/K1ABC" : "YW18FIFA";
        special_calling(mode, special);
        special_answering(mode, special);
        // Offline decoding clears the active own/peer context.
        ft8::decode(mode, std::vector<ft8::Sample>(ft8::sample_index(ft8::Time(ft8::slot_duration(mode)))));
        standard_calling_special_peer(mode, mode == ft8::Mode::FT4 ? "K9XYZ/3" : "DL2026HAM");
        dial_special_peer(mode);
        std::cout << "FT" << static_cast<int>(mode) << " hash learning and nonstandard QSOs passed\n";
        timeout_with_replies(mode);
        std::cout << "FT" << static_cast<int>(mode) << " ignored replies, timed out and accepted replies after turning the test off\n";
    }
    for (auto mode : {ft8::Mode::FT4, ft8::Mode::FT8}) logged_auto_reply(mode);
    std::cout << "ADIF and auto-answer filtering across restart and expiry passed in both modes\n";
    decode_transmit_slot();
    std::cout << "Full-duplex decoding published the transmit slot without triggering an automatic reply\n";
    ft8_ack_replaces_retry();
    ft8_late_ack_same_slot();
    ft8_ack_during_retry();
    std::cout << "FT8 RR73 replaced a planned retry and advanced to 73 with late decodes\n";
    late_ft8_auto_answer("CQ W9XYZ EN50", ft8::Kind::Locator, ft8::State::WaitingForReport);
    late_ft8_auto_answer("K1ABC W9XYZ EN50", ft8::Kind::Report, ft8::State::WaitingForRogerReport);
    late_ft8_report();
    late_ft8_cq_exchange();
    std::cout << "Late FT8 replies advanced the full exchange and preserved their waveforms\n";
    timeout();
    std::cout << "Automatic CQ retry limit, restart and return to RX passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

