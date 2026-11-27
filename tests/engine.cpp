// SPDX-License-Identifier: GPL-3.0-only
#include <libft8/libft8.hpp>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;

void check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

int main()
try {
    const auto boundary = ft8::Time(15s);
    check(ft8::slot_start(ft8::Mode::FT4, boundary + 9s) == boundary + 7500ms, "FT4 slot");
    check(ft8::sample_index(ft8::sample_time(12345678911)) == 12345678911, "sample time roundtrip");
    check(ft8::parse_message("CQ DX <K1ABC> FN42").source == "K1ABC", "CQ modifier");
    check(ft8::parse_message("K1ABC W9XYZ R-15").kind == ft8::Kind::RogerReport, "R+report");
    check(ft8::parse_message("K1ABC W9XYZ RR73").kind == ft8::Kind::RR73, "RR73 vs locator");
    auto signal = ft8::encode(ft8::Mode::FT4, "CQ K1ABC FN42");
    auto frame = std::make_shared<const ft8::Encoded>(std::move(signal));
    ft8::Playback plan{1, boundary, boundary + 300ms, boundary + 400ms, boundary + 5340ms,
                       boundary + 5600ms, ft8::Mode::FT4, 1500, frame};
    check(ft8::playback_offset(plan, boundary + 350ms) == 600, "late phase offset");
    check(!ft8::playback_offset(plan, boundary + 401ms), "expired late start");
    ft8::Config config;
    config.callsign = "K1ABC";
    config.locator = "FN42";
    config.mode = ft8::Mode::FT4;
    ft8::Transceiver engine(config);
    using Type = ft8::Command::Type;
    check(engine.command(ft8::Command{Type::CallCQ}), "submit unarmed CQ");
    auto await = [&](auto condition, auto timeout) {
        const auto end = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < end) {
            if (condition()) return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    check(await([&] {
        for (auto event : engine.take_events())
            if (event.type == ft8::Event::Type::CommandRejected) return true;
        return false;
    }, 1s), "unarmed CQ must be rejected");
    check(engine.command(ft8::Command{Type::ArmTx}) && engine.command(ft8::Command{Type::CallCQ}), "armed CQ");
    std::optional<ft8::Playback> tx;
    check(await([&] {
        for (auto action : engine.take_radio_actions()) {
            if (action.type == ft8::RadioAction::Type::Transmit) tx = action.tx;
        }
        return tx.has_value();
    }, 9s), "scheduler missed its CQ slot");
    check(tx->frame->message.text == "CQ K1ABC FN42", "scheduled CQ waveform");
    check(engine.command(ft8::Command{Type::Abort}), "abort submission");
    check(await([&] {
        for (auto action : engine.take_radio_actions())
            if (action.type == ft8::RadioAction::Type::Cancel && action.tx.id == tx->id) return true;
        return false;
    }, 1s), "abort must cancel the correct PTT/audio transaction");
    check(engine.command(ft8::Command{Type::CallCQ}), "schedule again");
    tx.reset();
    check(await([&] {
        for (auto action : engine.take_radio_actions())
            if (action.type == ft8::RadioAction::Type::Transmit) tx = action.tx;
        return tx.has_value();
    }, 9s), "schedule after abort");
    engine.stop();
    auto actions = engine.take_radio_actions();
    check(actions.size() == 1 && actions.front().type == ft8::RadioAction::Type::Cancel &&
          actions.front().tx.id == tx->id, "shutdown must release outstanding transaction");
    check(!engine.command(ft8::Command{Type::ArmTx}), "stopped engine rejects commands");
    std::cout << "UTC timing, late start, command serialization, CQ, abort and stop passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

