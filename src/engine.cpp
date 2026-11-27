// SPDX-License-Identifier: GPL-3.0-only
#include "detail.hpp"
#include "logbook.hpp"

#include <array>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <deque>
#include <set>
#include <stdexcept>
#include <thread>
#include <variant>

namespace ft8 {
namespace {
using namespace std::chrono;
using detail::Steady;
constexpr auto tick_period = 5ms;
constexpr auto final_decode_grace = 1100ms;
constexpr auto ft8_reply_delay = 1s;

unsigned parity(Mode mode, Time slot)
{
    return static_cast<unsigned>(floor<milliseconds>(slot.time_since_epoch()) / slot_duration(mode)) & 1U;
}

milliseconds nominal_start(Mode mode) { return mode == Mode::FT4 ? 300ms : 500ms; }

using Control = std::variant<Command, std::string>;

struct AudioBlock {
    std::int64_t first;
    std::vector<Sample> samples;
};

struct Job {
    std::uint64_t generation;
    Mode mode;
    Time slot;
    int pass;
    bool signal;
    detail::Context context;
    std::shared_ptr<const detail::Buffer> audio;
};

struct Result {
    std::uint64_t generation;
    Time slot;
    int pass;
    std::optional<Decode> decode;
};

enum class QsoTransmission { Initial, Reply, FinalReply };

struct Qso {
    State state;
    unsigned parity;
    std::string peer;
    std::optional<float> rx_hz;
    int tx_hz;
    Time expiry;
    Time last_sent{};
    unsigned attempts = 0;
    bool waiting = false;
    bool final_message = false;
    detail::Contact contact;
    std::optional<Decode> reply_after_tx{};
};

std::string format_report(int snr)
{
    char text[5]{};
    std::snprintf(text, sizeof(text), "%+03d", std::clamp(snr, -26, 49));
    return text;
}

int progress(State state)
{
    switch (state) {
    case State::Receiving:
    case State::SendingFreeText:
    case State::CallingCQ: return 0;
    case State::WaitingForReport: return 1;
    case State::WaitingForRogerReport: return 2;
    case State::WaitingForAcknowledgment: return 3;
    case State::Closing: return 4;
    }
    return 0;
}
} // namespace

struct Transceiver::Impl {
    Impl(Config cfg, ClockReader read_clock)
        : config(std::move(cfg)), clock(std::move(read_clock)), mode(config.mode), tx_hz(config.tx_hz),
          dial_frequency_hz(config.dial_frequency_hz), rx_dial_frequency_hz(config.rx_dial_frequency_hz)
    {
        config.validate();
        if (!config.callsign.empty()) {
            const auto cq = encode(mode, "CQ " + config.callsign + " " + config.locator.substr(0, 4),
                                   static_cast<float>(tx_hz), config.callsign);
            if (cq.message.kind != Kind::CQ || cq.message.source != config.callsign)
                throw std::invalid_argument("Callsign could not be encoded in a CQ");
        }
        logbook = std::make_unique<detail::Logbook>(config, clock().first,
            [this](Event event) { enqueue_event(std::move(event)); });
        publish(Event(Event::Type::StateChanged));
        decoder = std::jthread([this](std::stop_token token) {
            std::stop_callback on_stop(token, [this] { stop_decode.store(true); job_ready.notify_all(); });
            decode_loop();
        });
        scheduler = std::jthread([this] { run(); });
    }

    ~Impl() { stop(); }

    const Config config;
    const ClockReader clock;
    Mode mode;
    int tx_hz;
    std::int64_t dial_frequency_hz;
    std::int64_t rx_dial_frequency_hz;
    bool armed = false;
    AutoMode automatic = AutoMode::Off;
    std::atomic<bool> ignore_qso_replies{false};
    std::atomic<bool> decode_during_tx{false};
    std::optional<Qso> qso;
    std::optional<Playback> scheduled;
    std::shared_ptr<const Encoded> current_frame;
    bool handed_off = false;
    bool audio_started = false;
    // Remember confirmed transmit slots for decodes that arrive after TX finishes.
    std::array<Time, 2> last_tx_slots{Time::min(), Time::min()};
    std::uint64_t next_id = 0;
    std::uint64_t generation = 1;
    std::atomic<bool> stop_decode = false;
    Time rx_slot = Time::min();
    std::int64_t rx_offset = 0;
    std::size_t next_pass = 0;
    bool has_signal = false;
    detail::Buffer rx_audio{};
    Time decoded_slot = Time::min();
    std::set<std::pair<std::string, Kind>> seen;
    Time last_final = Time::min();
    std::deque<Decode> recent;

    std::atomic<bool> stopping = false;
    std::mutex shutdown_mutex;
    std::mutex io_mutex;
    std::condition_variable wake;
    std::deque<AudioBlock> audio_input;
    std::optional<std::uint64_t> receive_reset;
    std::deque<Control> commands;
    std::deque<RadioReport> reports;
    std::deque<Result> results;
    std::deque<Event> events;
    std::vector<RadioAction> actions;
    std::optional<TxTiming> tx_timing;

    std::mutex jobs_mutex;
    std::condition_variable job_ready;
    std::deque<Job> jobs;
    std::unique_ptr<detail::Logbook> logbook;
    std::jthread decoder;
    std::jthread scheduler;

    void stop()
    {
        std::scoped_lock lock(shutdown_mutex);
        if (stopping.exchange(true)) return;
        decoder.request_stop();
        wake.notify_all();
        if (scheduler.joinable()) scheduler.join();
        if (decoder.joinable()) decoder.join();
    }

    bool scheduled_cq() const
    {
        return scheduled && scheduled->frame->message.kind == Kind::CQ;
    }

    void publish(Event event)
    {
        if (event.utc == Time{}) event.utc = clock().first;
        event.mode = mode;
        event.armed = armed;
        event.automatic = automatic;
        if (qso) {
            event.state = qso->state;
            event.peer = qso->peer;
            event.retries = qso->attempts > 0 ? qso->attempts - 1 : 0;
        } else if (scheduled) {
            event.state = scheduled_cq() ? State::CallingCQ : State::SendingFreeText;
        }
        enqueue_event(std::move(event));
    }

    void enqueue_event(Event event)
    {
        std::lock_guard lock(io_mutex);
        if (events.size() >= 2048) {
            auto rx = std::find_if(events.begin(), events.end(),
                [](const Event& queued) { return queued.type == Event::Type::Rx; });
            events.erase(rx == events.end() ? events.begin() : rx);
        }
        events.push_back(std::move(event));
    }

    void note(Event::Type type, std::string detail = {})
    {
        Event event(type);
        event.detail = std::move(detail);
        publish(std::move(event));
    }

    void queue_action(RadioAction::Type type, const Playback& playback)
    {
        std::lock_guard lock(io_mutex);
        if (type == RadioAction::Type::Cancel) {
            std::erase_if(actions, [&](const RadioAction& action) { return action.tx.id == playback.id; });
        }
        actions.push_back({type, playback});
    }

    void clear_schedule(bool cancel)
    {
        if (scheduled && handed_off && cancel) queue_action(RadioAction::Type::Cancel, *scheduled);
        scheduled.reset();
        handed_off = false;
        audio_started = false;
    }

    void update_tx_timing()
    {
        std::optional<TxTiming> timing;
        if (scheduled) {
            if (!audio_started) timing = TxTiming{scheduled->audio_start, true};
        } else if (qso && qso->waiting && qso->state != State::Closing) {
            timing = TxTiming{qso->last_sent + 2 * slot_duration(mode) + nominal_start(mode), false};
        }
        // The scheduler is the sole writer. Lock only to publish a new value.
        if (timing == tx_timing) return;
        std::lock_guard lock(io_mutex);
        tx_timing = timing;
    }

    void finish(Outcome outcome, std::string reason)
    {
        const bool free_text = scheduled && !qso && scheduled->frame->message.kind == Kind::Text;
        clear_schedule(outcome != Outcome::Completed);
        if (qso) {
            Event event(Event::Type::Finished);
            event.outcome = outcome;
            event.detail = std::move(reason);
            publish(std::move(event));
            if (outcome == Outcome::Completed && !qso->peer.empty()) {
                try {
                    auto& contact = qso->contact;
                    contact.call = qso->peer;
                    contact.end = clock().first;
                    contact.mode = mode;
                    logbook->record(std::move(contact));
                } catch (const std::exception& e) {
                    note(Event::Type::LogError, e.what());
                }
            }
            qso.reset();
            current_frame.reset();
        } else if (free_text) {
            Event event(Event::Type::FreeTextFinished);
            event.outcome = outcome;
            event.detail = std::move(reason);
            publish(std::move(event));
        }
        note(Event::Type::StateChanged);
    }

    void flush_rx()
    {
        ++generation;
        rx_slot = decoded_slot = last_final = Time::min();
        recent.clear();
        seen.clear();
        {
            std::lock_guard lock(jobs_mutex);
            jobs.clear();
        }
    }

    milliseconds late() const
    {
        return milliseconds(mode == Mode::FT4 ? config.ft4_late_ms : config.ft8_late_ms);
    }

    Time next_slot(Time now, std::optional<unsigned> wanted) const
    {
        auto slot = slot_start(mode, now);
        if (now + milliseconds(config.ptt_lead_ms) > slot + nominal_start(mode) + late())
            slot += slot_duration(mode);
        if (wanted && parity(mode, slot) != *wanted) slot += slot_duration(mode);
        return slot;
    }

    void schedule(Time slot, std::shared_ptr<const Encoded> frame, int frequency, milliseconds delay = 0ms)
    {
        const auto nominal = slot + nominal_start(mode);
        const auto audio_start = nominal + delay;
        const auto latest_start = delay > 0ms ? std::min(audio_start + late(), nominal + ft8_reply_delay)
                                              : audio_start + late();
        const auto audio_end = audio_start + (sample_time(frame->samples.size()) - Time{});
        scheduled = Playback{++next_id, slot, audio_start, latest_start, audio_end,
            std::min(slot + slot_duration(mode), audio_end + 350ms), mode,
            static_cast<float>(frequency), std::move(frame)};
        handed_off = false;
        audio_started = false;
    }

    milliseconds reply_lead() const
    {
        return milliseconds(config.ptt_lead_ms) + 2 * tick_period;
    }

    void plan(Time slot, QsoTransmission transmission = QsoTransmission::Initial)
    {
        auto delay = 0ms;
        if (mode == Mode::FT8 && transmission != QsoTransmission::Initial) {
            const auto now = clock().first;
            const auto extra = ceil<milliseconds>(now + reply_lead() - (slot + nominal_start(mode)));
            if (extra > ft8_reply_delay) {
                slot = next_slot(now, qso->parity);
            } else if (extra > late()) {
                // Move the whole waveform to keep the first sync block.
                delay = extra;
            }
        }
        schedule(slot, current_frame, qso->tx_hz, delay);
        qso->waiting = false;
    }

    void start_free_text(std::string_view text, Time now)
    {
        if (!armed) throw std::runtime_error("Enable TX first");
        if (qso || scheduled) throw std::runtime_error("A QSO or transmission is already active");
        auto frame = std::make_shared<const Encoded>(detail::encode_free_text(mode, text, static_cast<float>(tx_hz)));
        const auto period = slot_duration(mode);
        auto slot = slot_start(mode, now) + period;
        if (clock().first + milliseconds(config.ptt_lead_ms) > slot + nominal_start(mode) + late())
            slot += period;
        schedule(slot, std::move(frame), tx_hz);
        note(Event::Type::StateChanged);
    }

    void send(State state, std::string_view payload, Time slot,
              QsoTransmission transmission = QsoTransmission::Initial)
    {
        auto frame = std::make_shared<const Encoded>(encode(mode, payload,
            static_cast<float>(qso->tx_hz), config.callsign, qso->peer));
        qso->state = state;
        qso->attempts = 0;
        qso->final_message = transmission == QsoTransmission::FinalReply;
        current_frame = std::move(frame);
        plan(slot, transmission);
        note(Event::Type::StateChanged);
    }

    void start_cq(Time now, std::optional<unsigned> wanted)
    {
        const auto slot = next_slot(now, wanted);
        const std::string payload = "CQ " + config.callsign + " " + config.locator.substr(0, 4);
        if (automatic == AutoMode::Off) {
            auto frame = std::make_shared<const Encoded>(encode(mode, payload, static_cast<float>(tx_hz), config.callsign));
            schedule(slot, std::move(frame), tx_hz);
            note(Event::Type::StateChanged);
            return;
        }

        qso = Qso{State::CallingCQ, parity(mode, slot), {}, {}, tx_hz,
                  now + seconds(config.qso_timeout_seconds), {}, 0, false, false, {}};
        qso->contact.dial_frequency_hz = dial_frequency_hz;
        qso->contact.rx_dial_frequency_hz = rx_dial_frequency_hz;
        send(State::CallingCQ, payload, slot);
    }

    bool supported_peer(std::string_view peer) const
    {
        return detail::standard_callsign(config.callsign) || detail::standard_callsign(peer);
    }

    bool is_direct_call(const Message& message) const
    {
        return message.destination == config.callsign &&
            (message.kind == Kind::Calls || message.kind == Kind::Locator || message.kind == Kind::Report);
    }

    void answer_direct_call(const Decode& row, std::string calls, Time slot)
    {
        const bool has_report = row.message.kind == Kind::Report;
        send(has_report ? State::WaitingForAcknowledgment : State::WaitingForRogerReport,
             std::move(calls) + (has_report ? " R" : " ") + format_report(row.snr_db), slot,
             QsoTransmission::Reply);
        qso->contact.start = row.slot;
        if (has_report) qso->contact.received = row.message.value;
    }

    void start_qso(std::string peer, const std::optional<Decode>& selected,
                   std::optional<unsigned> wanted, Time now)
    {
        if (!supported_peer(peer))
            throw std::invalid_argument("A standard FT4/FT8 QSO requires one standard callsign");
        auto slot = selected ? selected->slot + slot_duration(mode) : next_slot(now, wanted);
        const auto active_parity = parity(mode, slot);
        const auto rx_hz = selected ? std::optional(selected->frequency_hz) : std::nullopt;
        const int frequency = config.reply_on_rx_frequency && rx_hz
            ? std::clamp(static_cast<int>(std::lround(*rx_hz)), 200, 4900) : tx_hz;
        qso = Qso{State::WaitingForReport, active_parity, std::move(peer), rx_hz, frequency,
                  now + seconds(config.qso_timeout_seconds), {}, 0, false, false, {}};
        qso->contact.dial_frequency_hz = dial_frequency_hz;
        qso->contact.rx_dial_frequency_hz = rx_dial_frequency_hz;
        if (selected && (selected->message.kind == Kind::CQ || selected->message.kind == Kind::Locator) &&
            detail::locator_valid(selected->message.value))
            qso->contact.locator = selected->message.value;
        std::string calls = qso->peer + " " + config.callsign;
        try {
            if (selected && is_direct_call(selected->message)) {
                answer_direct_call(*selected, std::move(calls), slot);
            } else {
                // Introduce an own special call in full before using its hash in reports.
                send(State::WaitingForReport, detail::standard_callsign(config.callsign)
                    ? calls + " " + config.locator.substr(0, 4) : calls, slot,
                    selected ? QsoTransmission::Reply : QsoTransmission::Initial);
            }
        } catch (...) {
            qso.reset();
            throw;
        }
    }

    void apply(Command cmd, Time now)
    {
        using Type = Command::Type;
        switch (cmd.type) {
        case Type::ArmTx:
            if (config.callsign.empty())
                throw std::runtime_error("Set a callsign and locator to enable TX");
            armed = true;
            break;
        case Type::DisarmTx:
            armed = false;
            [[fallthrough]];
        case Type::Abort:
            automatic = AutoMode::Off;
            finish(Outcome::Aborted, "Canceled by operator");
            return;
        case Type::SetMode:
            detail::validate_mode(cmd.mode);
            if (cmd.mode != mode) {
                automatic = AutoMode::Off;
                finish(Outcome::Aborted, "Mode changed");
                mode = cmd.mode;
                last_tx_slots.fill(Time::min());
                flush_rx();
            }
            break;
        case Type::SetTxFrequency:
            if (cmd.tx_hz < 200 || cmd.tx_hz > 4900) throw std::invalid_argument("TX offset out of range");
            if (qso || scheduled) throw std::runtime_error("TX offset is locked during a QSO or transmission");
            tx_hz = cmd.tx_hz;
            break;
        case Type::SetDialFrequency:
            if (cmd.dial_frequency_hz < 0 || cmd.rx_dial_frequency_hz.value_or(0) < 0)
                throw std::invalid_argument("Dial frequencies must be non-negative");
            if (qso || scheduled) throw std::runtime_error("Dial frequency is locked during a QSO or transmission");
            dial_frequency_hz = cmd.dial_frequency_hz;
            if (cmd.rx_dial_frequency_hz) rx_dial_frequency_hz = *cmd.rx_dial_frequency_hz;
            break;
        case Type::SetAuto:
            if (cmd.automatic != AutoMode::Off && !armed) throw std::runtime_error("Enable TX first");
            automatic = cmd.automatic;
            if (automatic == AutoMode::Off && qso && qso->state == State::CallingCQ) {
                // Finish a CQ already on the air as a single transmission.
                qso.reset();
                current_frame.reset();
                if (!audio_started) clear_schedule(true);
            }
            break;
        case Type::CallCQ:
        case Type::StartQso:
            if (!armed) throw std::runtime_error("Enable TX first");
            if (qso || scheduled) throw std::runtime_error("A QSO or transmission is already active");
            if (cmd.tx_parity && *cmd.tx_parity > 1) throw std::invalid_argument("TX parity must be 0 or 1");
            if (cmd.type == Type::CallCQ) {
                start_cq(now, cmd.tx_parity);
                return;
            }
            if (cmd.selected && cmd.peer.empty()) cmd.peer = cmd.selected->message.source;
            cmd.peer = detail::canonical(cmd.peer);
            if (!detail::callsign_valid(cmd.peer) || cmd.peer == config.callsign)
                throw std::invalid_argument("Invalid QSO partner");
            if (!cmd.selected) {
                const auto item = std::find_if(recent.rbegin(), recent.rend(), [&](const Decode& row) {
                    return row.message.source == cmd.peer &&
                        (row.message.kind == Kind::CQ || row.message.destination == config.callsign);
                });
                if (item != recent.rend() && now - item->slot < 2 * slot_duration(mode)) cmd.selected = *item;
            }
            if (cmd.selected) {
                const auto& row = *cmd.selected;
                if (row.mode != mode || row.message.source != cmd.peer || !std::isfinite(row.frequency_hz) ||
                    row.frequency_hz < 100 || row.frequency_hz > 5200 ||
                    row.slot > now || row.slot != slot_start(mode, row.slot))
                    throw std::invalid_argument("Selected decode does not match the station, mode or slot");
                const auto period = slot_duration(mode);
                if (now - row.slot >= 2 * period) {
                    // Start a new call on the opposite slot parity after the old exchange has aged out.
                    cmd.tx_parity = parity(mode, row.slot + period);
                    cmd.selected.reset();
                }
            }
            start_qso(std::move(cmd.peer), cmd.selected, cmd.tx_parity, now);
            return;
        }
        note(Event::Type::StateChanged);
    }

    void on_decode(Decode row, Time now)
    {
        if (row.slot < decoded_slot) return;
        if (row.slot != decoded_slot) {
            seen.clear();
            decoded_slot = row.slot;
        }
        if (!seen.emplace(row.message.text, row.message.kind).second) return;
        const auto& message = row.message;
        const bool worked = message.kind == Kind::CQ && !message.source.empty() &&
                            logbook->worked_recently(message.source, now);
        if (message.kind == Kind::CQ && !message.source.empty() && !config.adif_log_path.empty())
            row.worked_recently = worked;
        recent.push_back(row);
        if (recent.size() > 256) recent.pop_front();
        Event event(Event::Type::Rx);
        event.utc = row.slot;
        event.frequency_hz = row.frequency_hz;
        event.rx = row;
        publish(std::move(event));

        if (!armed || row.slot == last_tx_slots[parity(mode, row.slot)] ||
            message.source.empty() || message.source == config.callsign ||
            !std::isfinite(row.frequency_hz) || row.frequency_hz < 100.f || row.frequency_hz > 5200.f ||
            (row.ap != 0 && row.quality < 0.17f)) return;
        const auto next = row.slot + slot_duration(mode);
        if (row.slot > now || (mode == Mode::FT4 && now > next + nominal_start(mode) + late())) return;
        if (!qso) {
            if (mode == Mode::FT8 && now + reply_lead() > next + nominal_start(mode) + ft8_reply_delay) return;
            if (!scheduled && automatic == AutoMode::AnswerCQ && supported_peer(message.source) &&
                (is_direct_call(message) || (message.kind == Kind::CQ && !worked)))
                start_qso(message.source, row, std::nullopt, now);
            return;
        }
        if (ignore_qso_replies.load() || message.destination != config.callsign ||
            (!qso->peer.empty() && message.source != qso->peer) ||
            (qso->rx_hz && std::abs(row.frequency_hz - *qso->rx_hz) > 75.f)) return;

        if (!expects_reply(message)) return;
        if (mode == Mode::FT8) {
            // The previous transmission may already have a retry scheduled.
            if (qso->attempts == 0 || row.slot <= qso->last_sent || parity(mode, row.slot) == qso->parity ||
                now >= next + slot_duration(mode)) return;
        } else if (!qso->waiting || row.slot != qso->last_sent + slot_duration(mode)) {
            return;
        }

        if (handed_off) {
            // Keep the first eligible reply, or prefer a final 73 over another R+report.
            if (!qso->reply_after_tx || message.kind == Kind::SignOff)
                qso->reply_after_tx = std::move(row);
            return;
        }
        apply_reply(row, next);
    }

    bool expects_reply(const Message& message) const
    {
        switch (qso->state) {
        case State::CallingCQ:
            return supported_peer(message.source) && is_direct_call(message);
        case State::WaitingForReport:
            return message.kind == Kind::Report;
        case State::WaitingForRogerReport:
            return message.kind == Kind::RogerReport;
        case State::WaitingForAcknowledgment:
            return message.kind == Kind::RR73 || message.kind == Kind::RRR;
        case State::Closing:
            return !qso->final_message && (message.kind == Kind::SignOff ||
                (message.kind == Kind::RogerReport && qso->attempts < 4));
        case State::Receiving:
        case State::SendingFreeText:
            return false;
        }
        return false;
    }

    void apply_reply(const Decode& row, Time slot)
    {
        const auto& message = row.message;
        const auto kind = message.kind;
        const auto state = qso->state;
        if (state == State::CallingCQ) {
            if (config.reply_on_rx_frequency)
                qso->tx_hz = std::clamp(static_cast<int>(std::lround(row.frequency_hz)), 200, 4900);
            qso->peer = message.source;
            qso->rx_hz = row.frequency_hz;
            try {
                answer_direct_call(row, qso->peer + " " + config.callsign, slot);
                if (kind == Kind::Locator) qso->contact.locator = message.value;
            } catch (...) {
                qso->peer.clear();
                qso->rx_hz.reset();
                qso->tx_hz = tx_hz;
                throw;
            }
            return;
        }
        if (state == State::Closing && kind == Kind::SignOff) {
            finish(Outcome::Completed, "73 received");
            return;
        }

        const std::string prefix = qso->peer + " " + config.callsign + " ";
        if (state == State::WaitingForReport) {
            send(State::WaitingForAcknowledgment, prefix + "R" + format_report(row.snr_db), slot, QsoTransmission::Reply);
            qso->contact.received = message.value;
        } else if (state == State::WaitingForRogerReport) {
            send(State::Closing, prefix + "RR73", slot, QsoTransmission::Reply);
            qso->contact.received = message.value.substr(1);
        } else if (state == State::WaitingForAcknowledgment) {
            send(State::Closing, prefix + "73", slot, QsoTransmission::FinalReply);
        } else if (state == State::Closing) {
            plan(slot, QsoTransmission::Reply);
        }
        qso->rx_hz = row.frequency_hz;
    }

    void radio_failure(std::string reason)
    {
        armed = false;
        automatic = AutoMode::Off;
        note(Event::Type::Radio, reason);
        finish(Outcome::RadioError, std::move(reason));
    }

    void on_report(const RadioReport& report)
    {
        if (!scheduled || !handed_off || scheduled->id != report.id) return;
        using Status = RadioReport::Status;
        if (report.status == Status::Failed) {
            radio_failure(report.detail.empty() ? "Radio rejected transmission" : report.detail);
        } else if (report.status == Status::Started && !audio_started) {
            if (report.audio_start < scheduled->audio_start ||
                !playback_offset(*scheduled, report.audio_start)) {
                radio_failure("TX started outside the authorized window");
                return;
            }
            audio_started = true;
            last_tx_slots[parity(mode, scheduled->slot)] = scheduled->slot;
            if (qso && !qso->peer.empty() && !qso->contact.start) qso->contact.start = report.audio_start;
            Event event(Event::Type::Tx);
            event.utc = scheduled->slot;
            event.audio_start = report.audio_start;
            event.frequency_hz = scheduled->frequency_hz;
            event.tx = scheduled->frame->message;
            publish(std::move(event));
        } else if (report.status == Status::Completed) {
            if (!audio_started) {
                radio_failure("Radio completed TX without acknowledging audio start");
                return;
            }
            if (!qso) {
                finish(Outcome::Completed, scheduled_cq() ? "CQ gesendet" : "Freitext gesendet");
                return;
            }
            qso->last_sent = scheduled->slot;
            const auto& sent = scheduled->frame->message;
            if (sent.kind == Kind::Report) qso->contact.sent = sent.value;
            if (sent.kind == Kind::RogerReport) qso->contact.sent = sent.value.substr(1);
            ++qso->attempts;
            clear_schedule(false);
            if (qso->final_message) finish(Outcome::Completed, "Final 73 sent");
            else {
                qso->waiting = true;
                note(Event::Type::StateChanged);
            }
        }
    }

    void tick(Time now)
    {
        const auto period = slot_duration(mode);
        const auto lead = milliseconds(config.ptt_lead_ms);
        if (!qso && !scheduled) {
            if (armed && automatic == AutoMode::CallCQ) start_cq(now, std::nullopt);
            else return;
        }
        if (qso && now >= qso->expiry && !handed_off) {
            finish(Outcome::Timeout, "QSO time limit reached");
            return;
        }
        if (qso && qso->reply_after_tx && !scheduled) {
            const auto row = std::exchange(qso->reply_after_tx, std::nullopt);
            if (expects_reply(row->message))
                apply_reply(*row, std::max(row->slot + period, qso->last_sent + 2 * period));
        }
        if (qso && qso->waiting) {
            const auto receive_slot = qso->last_sent + period;
            const auto reply_slot = receive_slot + period;
            // A WSJT-X final-pass report can arrive after the immediate TX cutoff.
            // Keep the expected RX slot eligible until the decode completes or its budget expires.
            const auto retry_at = mode == Mode::FT8
                ? reply_slot + final_decode_grace + tick_period
                : reply_slot + nominal_start(mode) + late() - lead - 15ms;
            if (last_final >= receive_slot || now >= retry_at) {
                if (qso->state == State::Closing) {
                    // RR73 already acknowledged both reports. A final 73 is optional.
                    if (now >= reply_slot + nominal_start(mode) + late())
                        finish(Outcome::Completed, "RR73 sent; no final 73 received");
                } else if (qso->attempts >= 4) {
                    finish(Outcome::Timeout, "No answer after three repetitions");
                } else {
                    plan(std::max(reply_slot, next_slot(now, qso->parity)));
                }
            }
        }
        if (!scheduled) return;
        if (handed_off) {
            if ((!audio_started && now > scheduled->latest_audio_start + 100ms) ||
                now > scheduled->ptt_deadline + 60ms) radio_failure("Radio acknowledgement timed out");
            return;
        }
        if (now + lead > scheduled->latest_audio_start) {
            Event event(Event::Type::SlotMissed);
            event.utc = scheduled->slot;
            event.detail = "Audio and PTT cannot be ready within this slot";
            publish(std::move(event));
            if (qso) plan(next_slot(now, qso->parity));
            else if (scheduled_cq())
                schedule(next_slot(now, parity(mode, scheduled->slot)), scheduled->frame, tx_hz);
            else finish(Outcome::Timeout, "Freitext-Sendeslot verpasst");
            return;
        }
        if (now + lead >= scheduled->audio_start) {
            queue_action(RadioAction::Type::Transmit, *scheduled);
            handed_off = true;
        }
    }

    void queue_pass(int pass)
    {
        detail::Context context;
        context.own = config.callsign;
        context.tx_hz = tx_hz;
        if (qso) {
            context.progress = progress(qso->state);
            context.peer = qso->peer;
            context.tx_hz = qso->tx_hz;
            if (qso->rx_hz) context.rx_hz = static_cast<int>(std::lround(*qso->rx_hz));
            context.ap = config.use_ap && !qso->peer.empty();
        }
        auto snapshot = has_signal ? std::make_shared<const detail::Buffer>(rx_audio) : nullptr;
        std::lock_guard lock(jobs_mutex);
        while (!jobs.empty() && jobs.front().slot < rx_slot - slot_duration(mode)) jobs.pop_front();
        jobs.push_back({generation, mode, rx_slot, pass, has_signal, std::move(context), std::move(snapshot)});
        job_ready.notify_one();
    }

    void receive(const AudioBlock& block, Time now)
    {
        const auto period = slot_duration(mode);
        const auto slot_samples = sample_index(Time(period));
        const bool receive_during_tx = decode_during_tx.load(std::memory_order_relaxed);
        auto first = block.first;
        std::size_t used = 0;
        while (used < block.samples.size()) {
            const auto slot = slot_start(mode, sample_time(first));
            const auto offset = first - sample_index(slot);
            const auto count = static_cast<std::size_t>(std::min<std::int64_t>(slot_samples - offset,
                static_cast<std::int64_t>(block.samples.size() - used)));
            const bool tx_slot = (scheduled && handed_off && scheduled->slot == slot) ||
                                 (qso && qso->last_sent == slot);
            if (slot >= rx_slot && slot + period + 2s >= now && slot <= now + 1s &&
                (receive_during_tx || !tx_slot)) {
                if (rx_slot != slot) {
                    rx_slot = slot;
                    rx_offset = 0;
                    next_pass = 0;
                    rx_audio.fill(0);
                    has_signal = false;
                }
                const auto end = offset + static_cast<std::int64_t>(count);
                auto cursor = std::max(offset, rx_offset);
                const auto passes = mode == Mode::FT4 ? std::size_t{1} : detail::phases.size();
                while (next_pass < passes) {
                    const auto cutoff = mode == Mode::FT4 ? detail::ft4_cutoff : detail::ft8_cutoffs[next_pass];
                    if (cursor < std::min(end, cutoff)) {
                        const auto from = block.samples.begin() + static_cast<std::ptrdiff_t>(used + (cursor - offset));
                        const auto n = std::min(end, cutoff) - cursor;
                        std::copy_n(from, n, rx_audio.begin() + cursor);
                        has_signal |= std::any_of(from, from + n, [](Sample sample) { return sample != 0; });
                        cursor += n;
                    }
                    if (end < cutoff) break;
                    queue_pass(mode == Mode::FT4 ? 21 : detail::phases[next_pass]);
                    ++next_pass;
                }
                rx_offset = std::max(rx_offset, end);
            }
            used += count;
            first += static_cast<std::int64_t>(count);
        }
    }

    void result(Result item)
    {
        std::lock_guard lock(io_mutex);
        if (results.size() >= 1024 && !results.empty()) results.pop_front();
        results.push_back(std::move(item));
        wake.notify_one();
    }

    void decode_loop()
    {
        std::unique_lock<std::mutex> codec_lock;
        Time held_slot = Time::min();
        std::uint64_t held_generation = 0;
        const auto unlock = [&] {
            if (codec_lock.owns_lock()) codec_lock.unlock();
            held_slot = Time::min();
        };
        while (!stop_decode.load()) {
            std::optional<Job> job;
            {
                std::unique_lock lock(jobs_mutex);
                // Retain the RX state only until the end of the current staged slot.
                job_ready.wait_for(lock, 25ms, [&] { return !jobs.empty() || stop_decode.load(); });
                if (stop_decode.load()) break;
                if (!jobs.empty()) {
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
            }
            if (!job) {
                if (held_slot != Time::min() && clock().first > held_slot + 16s) unlock();
                continue;
            }
            const auto& item = *job;
            const bool final = item.pass == 21 || item.pass == 50;
            const bool compatible = held_slot == item.slot && held_generation == item.generation;
            if (!compatible) unlock();
            if (item.signal) {
                const auto period = slot_duration(item.mode);
                const auto deadline = item.slot + (item.pass == 41 ? 13400ms :
                    item.pass == 47 ? 14300ms : period + final_decode_grace);
                if ((final || item.pass == 41 || compatible) &&
                    (clock().first < deadline || (item.pass == 47 && compatible))) {
                    if (!codec_lock.owns_lock()) {
                        codec_lock = std::unique_lock(detail::receive_codec, std::try_to_lock);
                        if (codec_lock.owns_lock()) {
                            held_slot = item.slot;
                            held_generation = item.generation;
                        }
                    }
                    if (codec_lock.owns_lock()) {
                        try {
                            // A busy/missing first stage must still permit a fresh final pass.
                            if (item.pass == 50 && !compatible) {
                                auto reset_options = config.decode;
                                reset_options.depth = 1;
                                detail::decode_pass(item.mode, item.slot, *item.audio, 41, reset_options,
                                    item.context, {}, [](Decode) {});
                            }
                            detail::decode_pass(item.mode, item.slot, *item.audio, item.pass, config.decode,
                                item.context, {Steady::now() + (deadline - clock().first), &stop_decode},
                                [&](Decode row) { result({item.generation, item.slot, item.pass, std::move(row)}); });
                        } catch (...) {
                            // A callback allocation failure must not strand the codec lock.
                            unlock();
                        }
                    }
                }
            }
            if (final) {
                unlock();
                result({item.generation, item.slot, item.pass, {}});
            }
        }
    }

    bool enqueue_control(Control control, bool urgent = false)
    {
        std::lock_guard lock(io_mutex);
        if (stopping.load()) return false;
        if (urgent) commands.clear();
        if (commands.size() >= 128) return false;
        commands.push_back(std::move(control));
        wake.notify_one();
        return true;
    }

    void run()
    {
        auto [last_wall, last_steady] = clock();
        while (!stopping.load()) {
            std::deque<AudioBlock> audio;
            std::optional<std::uint64_t> reset;
            std::deque<Control> incoming;
            std::deque<RadioReport> radio;
            std::deque<Result> decoded;
            {
                std::unique_lock lock(io_mutex);
                wake.wait_for(lock, tick_period, [&] {
                    return stopping.load() || !audio_input.empty() || !commands.empty() ||
                           receive_reset || !reports.empty() || !results.empty();
                });
                audio.swap(audio_input);
                reset = std::exchange(receive_reset, std::nullopt);
                incoming.swap(commands);
                radio.swap(reports);
                decoded.swap(results);
            }
            if (stopping.load()) break;
            const auto [now, monotonic] = clock();
            const auto step = (now - last_wall) - (monotonic - last_steady);
            if (step > 150ms || step < -150ms) {
                armed = false;
                automatic = AutoMode::Off;
                finish(Outcome::ClockChanged, "UTC clock changed");
                last_tx_slots.fill(Time::min());
                flush_rx();
            }
            last_wall = now;
            last_steady = monotonic;

            if (reset) {
                flush_rx();
                Event event(Event::Type::ReceiveReset);
                event.request_id = *reset;
                publish(std::move(event));
            }
            for (auto& cmd : incoming) {
                auto* command = std::get_if<Command>(&cmd);
                const auto id = command ? command->request_id : 0;
                try {
                    if (command) apply(std::move(*command), now);
                    else start_free_text(std::get<std::string>(cmd), now);
                    if (id) {
                        Event event(Event::Type::CommandApplied);
                        event.request_id = id;
                        publish(std::move(event));
                    }
                } catch (const std::exception& e) {
                    Event event(Event::Type::CommandRejected);
                    event.request_id = id;
                    event.detail = e.what();
                    publish(std::move(event));
                }
            }
            for (const auto& report : radio) on_report(report);
            for (const auto& item : decoded) {
                if (item.generation != generation) continue;
                if (item.decode) {
                    try {
                        on_decode(*item.decode, now);
                    } catch (const std::exception& e) {
                        note(Event::Type::CommandRejected, e.what());
                    }
                } else {
                    last_final = std::max(last_final, item.slot);
                }
            }
            try {
                tick(clock().first);
                for (const auto& block : audio) receive(block, now);
            } catch (const std::exception& e) {
                radio_failure(e.what());
            }
            update_tx_timing();
        }
        armed = false;
        automatic = AutoMode::Off;
        finish(Outcome::Aborted, "Transceiver stopped");
        update_tx_timing();
    }
};

Transceiver::Transceiver(Config config)
    : Transceiver(std::move(config), [] { return std::pair{Time::clock::now(), Steady::now()}; }) {}

Transceiver::Transceiver(Config config, ClockReader clock)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(clock))) {}
Transceiver::~Transceiver() = default;

bool Transceiver::reset_receive(std::uint64_t request_id)
{
    std::lock_guard lock(impl_->io_mutex);
    if (impl_->stopping.load()) return false;
    impl_->audio_input.clear();
    impl_->receive_reset = request_id;
    impl_->wake.notify_one();
    return true;
}

bool Transceiver::submit_audio(std::int64_t first, std::span<const Sample> samples)
{
    if (samples.empty() || samples.size() > static_cast<std::size_t>(sample_rate)) return false;
    const auto now = sample_index(impl_->clock().first);
    if (first < now - 35LL * sample_rate || first > now + 2LL * sample_rate) return false;
    std::lock_guard lock(impl_->io_mutex);
    if (impl_->stopping.load() || impl_->audio_input.size() >= 128) return false;
    impl_->audio_input.push_back({first, {samples.begin(), samples.end()}});
    impl_->wake.notify_one();
    return true;
}

bool Transceiver::command(Command command)
{
    const bool urgent = command.type == Command::Type::Abort || command.type == Command::Type::DisarmTx;
    return impl_->enqueue_control(std::move(command), urgent);
}

bool Transceiver::send_free_text(std::string_view text)
{
    return impl_->enqueue_control(std::string(text));
}

void Transceiver::set_ignore_qso_replies(bool ignore) noexcept
{
    impl_->ignore_qso_replies.store(ignore);
}

void Transceiver::set_decode_during_tx(bool enabled) noexcept
{
    impl_->decode_during_tx.store(enabled, std::memory_order_relaxed);
}

bool Transceiver::report_radio(RadioReport report)
{
    std::lock_guard lock(impl_->io_mutex);
    if (impl_->stopping.load() || impl_->reports.size() >= 128) return false;
    impl_->reports.push_back(std::move(report));
    impl_->wake.notify_one();
    return true;
}

std::vector<RadioAction> Transceiver::take_radio_actions()
{
    std::lock_guard lock(impl_->io_mutex);
    std::vector<RadioAction> result;
    result.swap(impl_->actions);
    return result;
}

std::vector<Event> Transceiver::take_events()
{
    return take_events_with_timing().first;
}

std::pair<std::vector<Event>, std::optional<TxTiming>> Transceiver::take_events_with_timing()
{
    std::lock_guard lock(impl_->io_mutex);
    std::vector<Event> output(std::make_move_iterator(impl_->events.begin()),
                              std::make_move_iterator(impl_->events.end()));
    impl_->events.clear();
    return {std::move(output), impl_->tx_timing};
}

void Transceiver::stop() { impl_->stop(); }
} // namespace ft8

