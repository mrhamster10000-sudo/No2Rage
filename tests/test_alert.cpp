#include "mnm/app/alert_engine.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

constexpr auto base = std::chrono::steady_clock::time_point{std::chrono::hours{1}};
constexpr auto wait_limit = std::chrono::seconds{5};

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

ProbeResult success(std::string id, std::chrono::milliseconds latency) {
    return ProbeResult{std::move(id), ProbeStatus::Success, latency};
}

ProbeResult timeout(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Timeout};
}

ProbeResult error(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Error, {}, std::make_error_code(std::errc::io_error)};
}

ProbeResult cancelled(std::string id) {
    return ProbeResult{std::move(id), ProbeStatus::Cancelled};
}

Target target_a() {
    return Target{"a", "Alpha", "192.0.2.1", true, 300ms};
}

CycleEvent cycle(CycleId id, std::chrono::steady_clock::time_point at, Target target, ProbeResult result) {
    CycleEvent event;
    event.cycle_id = id;
    event.completed_at = at;
    event.outcomes.push_back(TargetProbeOutcome{std::move(target), std::move(result)});
    return event;
}

class RecordingSound final : public AlertSoundNotifier {
public:
    bool notify(const AlertEvent& event) override {
        ++calls;
        if (throw_error) throw std::runtime_error("sound failure");
        if (!result) return false;
        ++delivered;
        events.push_back(event);
        return true;
    }

    bool result = true;
    bool throw_error = false;
    int calls = 0;
    int delivered = 0;
    std::vector<AlertEvent> events;
};

class RecordingVisual final : public AlertVisualNotifier {
public:
    bool notify(const AlertEvent& event) override {
        ++calls;
        if (throw_error) throw std::runtime_error("visual failure");
        if (!result) return false;
        ++delivered;
        events.push_back(event);
        return true;
    }

    bool result = true;
    bool throw_error = false;
    int calls = 0;
    int delivered = 0;
    std::vector<AlertEvent> events;
};

void test_consecutive_timeout_rule_and_cooldown() {
    AlertConfig config;
    config.rules.consecutive_timeouts = 2;
    config.rules.packet_loss_percent = 0.0;
    config.rules.average_jitter = ProbeLatency{0};
    config.rules.connection_recovery = false;
    config.cooldown = 10s;
    RecordingSound sound;
    RecordingVisual visual;
    AlertEngine engine(config, &sound, &visual);
    MonitoringStatistics stats;
    const auto target = target_a();

    stats.record("a", timeout("a"));
    auto alerts = engine.process(cycle(1, base, target, timeout("a")), stats);
    check(alerts.empty() && sound.events.empty() && visual.events.empty(),
          "timeout below threshold must not alert");

    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(2, base + 1s, target, timeout("a")), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::ConsecutiveTimeouts,
          "consecutive timeout alert missing");
    check(alerts[0].target_id == "a" && alerts[0].target_label == "Alpha (a) 192.0.2.1",
          "alert target fields mismatch");
    check(alerts[0].message.find("2 consecutive timeouts (threshold 2)") != std::string::npos,
          "consecutive timeout message mismatch");
    check(alerts[0].occurred_at == base + 1s, "alert timestamp mismatch");
    check(sound.events.size() == 1 && visual.events.size() == 1,
          "both notification channels should receive the alert");

    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(3, base + 2s, target, timeout("a")), stats);
    check(alerts.empty() && sound.events.size() == 1 && visual.events.size() == 1,
          "cooldown must suppress repeated notifications");

    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(4, base + 11s, target, timeout("a")), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::ConsecutiveTimeouts,
          "alert must fire after cooldown expires");
    check(sound.events.size() == 2 && visual.events.size() == 2,
          "notification count after cooldown mismatch");
    check(engine.emitted_alert_count() == 2 && engine.notification_failure_count() == 0,
          "engine counters mismatch");
}

void test_packet_loss_and_jitter_rules() {
    AlertConfig config;
    config.rules.consecutive_timeouts = 0;
    config.rules.packet_loss_percent = 30.0;
    config.rules.average_jitter = 25ms;
    config.rules.connection_recovery = false;
    config.cooldown = 10s;
    RecordingSound sound;
    RecordingVisual visual;
    AlertEngine engine(config, &sound, &visual);
    MonitoringStatistics stats;
    const auto target = target_a();

    stats.record("a", success("a", 10ms));
    auto alerts = engine.process(cycle(1, base, target, success("a", 10ms)), stats);
    check(alerts.empty(), "initial success must not alert");

    stats.record("a", success("a", 40ms));
    alerts = engine.process(cycle(2, base + 1s, target, success("a", 40ms)), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::AverageJitter,
          "average jitter alert missing");
    check(alerts[0].message.find("average jitter 30.00 ms (threshold 25.00 ms)") != std::string::npos,
          "average jitter message mismatch");

    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(3, base + 2s, target, timeout("a")), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::PacketLoss,
          "packet-loss alert missing");
    check(alerts[0].message.find("packet loss 33.33% (threshold 30.00%)") != std::string::npos,
          "packet-loss message mismatch");
    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(4, base + 3s, target, timeout("a")), stats);
    check(alerts.empty(), "active jitter and loss alerts must honor cooldown");

    AlertConfig disabled;
    disabled.rules.consecutive_timeouts = 0;
    disabled.rules.packet_loss_percent = 0.0;
    disabled.rules.average_jitter = ProbeLatency{0};
    disabled.rules.connection_recovery = false;
    RecordingSound quiet_sound;
    RecordingVisual quiet_visual;
    AlertEngine quiet(disabled, &quiet_sound, &quiet_visual);
    MonitoringStatistics quiet_stats;
    quiet_stats.record("a", success("a", 10ms));
    quiet_stats.record("a", success("a", 500ms));
    quiet_stats.record("a", timeout("a"));
    quiet_stats.record("a", timeout("a"));
    alerts = quiet.process(cycle(1, base, target, timeout("a")), quiet_stats);
    check(alerts.empty() && quiet_sound.events.empty() && quiet_visual.events.empty(),
          "zero thresholds must disable their rules");
}

void test_connection_recovery_and_reset() {
    AlertConfig config;
    config.rules.consecutive_timeouts = 0;
    config.rules.packet_loss_percent = 0.0;
    config.rules.average_jitter = ProbeLatency{0};
    config.rules.connection_recovery = true;
    config.cooldown = 0ms;
    RecordingSound sound;
    RecordingVisual visual;
    AlertEngine engine(config, &sound, &visual);
    MonitoringStatistics stats;
    const auto target = target_a();

    stats.record("a", success("a", 10ms));
    auto alerts = engine.process(cycle(1, base, target, success("a", 10ms)), stats);
    check(alerts.empty(), "initial online success must not be a recovery");

    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(2, base + 1s, target, timeout("a")), stats);
    check(alerts.empty(), "timeout must not emit recovery");

    stats.record("a", cancelled("a"));
    alerts = engine.process(cycle(3, base + 2s, target, cancelled("a")), stats);
    check(alerts.empty(), "cancelled probe must not alert or clear offline state");

    stats.record("a", error("a"));
    alerts = engine.process(cycle(4, base + 3s, target, error("a")), stats);
    check(alerts.empty(), "probe error must not emit recovery");

    stats.record("a", success("a", 10ms));
    alerts = engine.process(cycle(5, base + 4s, target, success("a", 10ms)), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::ConnectionRecovery,
          "recovery after timeout/error missing");
    check(alerts[0].message.find("connection recovered") != std::string::npos,
          "recovery message mismatch");

    stats.record("a", success("a", 10ms));
    alerts = engine.process(cycle(6, base + 5s, target, success("a", 10ms)), stats);
    check(alerts.empty(), "continued success must not repeat recovery");

    stats.record("a", timeout("a"));
    engine.process(cycle(7, base + 6s, target, timeout("a")), stats);
    engine.reset();
    check(engine.emitted_alert_count() == 0 && engine.notification_failure_count() == 0,
          "reset must clear counters");
    stats.record("a", success("a", 10ms));
    alerts = engine.process(cycle(8, base + 7s, target, success("a", 10ms)), stats);
    check(alerts.empty(), "reset must clear per-session offline state");

    stats.record("a", timeout("a"));
    engine.process(cycle(9, base + 8s, target, timeout("a")), stats);
    stats.record("a", success("a", 10ms));
    alerts = engine.process(cycle(10, base + 9s, target, success("a", 10ms)), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::ConnectionRecovery,
          "recovery after reset mismatch");

    AlertConfig no_recovery = config;
    no_recovery.rules.connection_recovery = false;
    AlertEngine quiet(no_recovery);
    MonitoringStatistics quiet_stats;
    quiet_stats.record("a", timeout("a"));
    quiet.process(cycle(1, base, target, timeout("a")), quiet_stats);
    quiet_stats.record("a", success("a", 10ms));
    alerts = quiet.process(cycle(2, base + 1s, target, success("a", 10ms)), quiet_stats);
    check(alerts.empty(), "disabled recovery rule must not alert");
}

void test_independent_channels_and_isolated_failures() {
    AlertConfig config;
    config.rules.consecutive_timeouts = 1;
    config.rules.packet_loss_percent = 0.0;
    config.rules.average_jitter = ProbeLatency{0};
    config.rules.connection_recovery = false;
    config.cooldown = 0ms;
    const auto target = target_a();
    MonitoringStatistics stats;
    stats.record("a", timeout("a"));
    const auto event = cycle(1, base, target, timeout("a"));

    config.sound_enabled = false;
    config.visual_enabled = true;
    RecordingSound no_sound;
    RecordingVisual visual;
    AlertEngine visual_only(config, &no_sound, &visual);
    auto alerts = visual_only.process(event, stats);
    check(alerts.size() == 1 && no_sound.calls == 0 && visual.delivered == 1,
          "visual-only setting must skip sound");

    config.sound_enabled = true;
    config.visual_enabled = false;
    RecordingSound sound;
    RecordingVisual no_visual;
    AlertEngine sound_only(config, &sound, &no_visual);
    alerts = sound_only.process(event, stats);
    check(alerts.size() == 1 && sound.delivered == 1 && no_visual.calls == 0,
          "sound-only setting must skip visual");

    config.sound_enabled = true;
    config.visual_enabled = true;
    RecordingSound throwing_sound;
    throwing_sound.throw_error = true;
    RecordingVisual failing_visual;
    failing_visual.result = false;
    AlertEngine failing(config, &throwing_sound, &failing_visual);
    alerts = failing.process(event, stats);
    check(alerts.size() == 1, "notification failures must not suppress the alert result");
    check(throwing_sound.calls == 1 && failing_visual.calls == 1,
          "one failing channel must not prevent the other channel from running");
    check(failing.notification_failure_count() == 2, "notification failure count mismatch");
    check(failing.emitted_alert_count() == 1, "emitted alert count mismatch");

    RecordingSound bad_result_sound;
    bad_result_sound.result = false;
    RecordingVisual good_visual;
    AlertEngine partial(config, &bad_result_sound, &good_visual);
    alerts = partial.process(event, stats);
    check(alerts.size() == 1 && partial.notification_failure_count() == 1 &&
              good_visual.delivered == 1,
          "false-returning notifier must be isolated");
}

void test_concurrent_processing_is_thread_safe() {
    AlertConfig config;
    config.rules.consecutive_timeouts = 1;
    config.rules.packet_loss_percent = 0.0;
    config.rules.average_jitter = ProbeLatency{0};
    config.rules.connection_recovery = false;
    config.cooldown = 60s;
    RecordingSound sound;
    RecordingVisual visual;
    AlertEngine engine(config, &sound, &visual);
    MonitoringStatistics stats;
    const auto target = target_a();
    stats.record("a", timeout("a"));
    const auto event = cycle(1, base, target, timeout("a"));

    constexpr int workers = 8;
    std::atomic<int> ready{0};
    std::mutex mutex;
    std::condition_variable cv;
    bool start = false;
    std::vector<std::size_t> alert_counts(workers, 0);
    std::vector<std::jthread> threads;
    for (int i = 0; i < workers; ++i) {
        threads.emplace_back([&, i] {
            {
                std::unique_lock lock(mutex);
                ++ready;
                cv.notify_all();
                cv.wait_for(lock, wait_limit, [&] { return start; });
            }
            alert_counts[static_cast<std::size_t>(i)] = engine.process(event, stats).size();
        });
    }
    {
        std::unique_lock lock(mutex);
        check(cv.wait_for(lock, wait_limit, [&] { return ready == workers; }),
              "concurrent alert workers did not start");
        start = true;
        cv.notify_all();
    }
    threads.clear();
    std::size_t total = 0;
    for (const auto count : alert_counts) total += count;
    check(total == 1 && sound.calls == 1 && visual.calls == 1,
          "cooldown must emit exactly one alert under concurrent processing");
    check(engine.emitted_alert_count() == 1 && engine.notification_failure_count() == 0,
          "concurrent engine counters mismatch");
}

void test_forget_target_is_scoped_and_preserves_emitted_history() {
    AlertConfig config;
    config.rules.consecutive_timeouts = 1;
    config.rules.packet_loss_percent = 0.0;
    config.rules.average_jitter = ProbeLatency{0};
    config.rules.connection_recovery = true;
    config.cooldown = 60s;
    RecordingSound sound;
    RecordingVisual visual;
    AlertEngine engine(config, &sound, &visual);
    MonitoringStatistics stats;
    const auto a = target_a();
    const Target b{"b", "Beta", "192.0.2.2", true, 300ms};

    stats.record("a", timeout("a"));
    stats.record("b", timeout("b"));
    auto alerts = engine.process(cycle(1, base, a, timeout("a")), stats);
    auto event = cycle(2, base + 1s, b, timeout("b"));
    auto b_alerts = engine.process(event, stats);
    check(alerts.size() == 1 && b_alerts.size() == 1 && sound.events.size() == 2 &&
              visual.events.size() == 2 && engine.emitted_alert_count() == 2,
          "initial per-target alert state mismatch");

    engine.forget_target("a");
    check(engine.emitted_alert_count() == 2 && engine.notification_failure_count() == 0 &&
              sound.events.size() == 2 && visual.events.size() == 2,
          "forget_target deleted emitted alert history or changed counters");

    // The success must not recover the forgotten offline state. The other
    // target's offline state must remain intact.
    stats.forget("a");
    stats.record("a", success("a", 10ms));
    alerts = engine.process(cycle(3, base + 2s, a, success("a", 10ms)), stats);
    check(alerts.empty(), "forgotten offline state produced a stale recovery");
    stats.record("b", success("b", 10ms));
    b_alerts = engine.process(cycle(4, base + 3s, b, success("b", 10ms)), stats);
    check(b_alerts.size() == 1 && b_alerts[0].type == AlertType::ConnectionRecovery,
          "forget_target changed another target's offline state");

    // Cooldown is per target too: a fresh failure alerts immediately even
    // though the original failure is still inside the configured cooldown.
    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(5, base + 4s, a, timeout("a")), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::ConsecutiveTimeouts &&
              alerts[0].target_id == "a" && sound.events.size() == 4 && visual.events.size() == 4,
          "forget_target retained stale cooldown state");
}

void test_set_config_preserves_offline_cooldown_and_counters() {
    AlertConfig config;
    config.rules.consecutive_timeouts = 1;
    config.rules.packet_loss_percent = 0.0;
    config.rules.average_jitter = ProbeLatency{0};
    config.rules.connection_recovery = true;
    config.cooldown = 10s;
    RecordingSound sound;
    sound.result = false;
    RecordingVisual visual;
    AlertEngine engine(config, &sound, &visual);
    MonitoringStatistics stats;
    const auto target = target_a();
    const auto same_config = [](const AlertConfig& left, const AlertConfig& right) {
        return left.cooldown == right.cooldown && left.sound_enabled == right.sound_enabled &&
               left.visual_enabled == right.visual_enabled &&
               left.rules.consecutive_timeouts == right.rules.consecutive_timeouts &&
               left.rules.packet_loss_percent == right.rules.packet_loss_percent &&
               left.rules.average_jitter == right.rules.average_jitter &&
               left.rules.connection_recovery == right.rules.connection_recovery;
    };

    stats.record("a", timeout("a"));
    auto alerts = engine.process(cycle(1, base, target, timeout("a")), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::ConsecutiveTimeouts &&
              engine.emitted_alert_count() == 1 && engine.notification_failure_count() == 1 &&
              sound.calls == 1 && visual.delivered == 1,
          "initial alert state fixture mismatch");

    AlertConfig updated = config;
    updated.rules.consecutive_timeouts = 2;
    updated.sound_enabled = false;
    updated.visual_enabled = false;
    engine.set_config(updated);
    check(same_config(engine.config(), updated) && engine.emitted_alert_count() == 1 &&
              engine.notification_failure_count() == 1 && sound.calls == 1 && visual.delivered == 1,
          "set_config changed counters or notification history");

    // The new threshold would fire here if set_config discarded the existing
    // consecutive-timeout cooldown entry.
    stats.record("a", timeout("a"));
    alerts = engine.process(cycle(2, base + 1s, target, timeout("a")), stats);
    check(alerts.empty() && engine.emitted_alert_count() == 1 &&
              engine.notification_failure_count() == 1 && sound.calls == 1 && visual.delivered == 1,
          "set_config discarded the existing timeout cooldown");

    AlertConfig recovery_only = updated;
    recovery_only.rules.consecutive_timeouts = 0;
    recovery_only.sound_enabled = true;
    recovery_only.visual_enabled = true;
    engine.set_config(recovery_only);
    check(same_config(engine.config(), recovery_only) && engine.emitted_alert_count() == 1 &&
              engine.notification_failure_count() == 1,
          "recovery configuration update changed engine counters");
    stats.record("a", success("a", 10ms));
    alerts = engine.process(cycle(3, base + 2s, target, success("a", 10ms)), stats);
    check(alerts.size() == 1 && alerts[0].type == AlertType::ConnectionRecovery &&
              engine.emitted_alert_count() == 2 && engine.notification_failure_count() == 2 &&
              sound.calls == 2 && visual.delivered == 2,
          "set_config discarded the target's offline state");

    // Recovery has its own cooldown key. Reconfigure again while offline, then
    // recover inside that cooldown without changing either counter or history.
    stats.record("a", timeout("a"));
    check(engine.process(cycle(4, base + 3s, target, timeout("a")), stats).empty(),
          "disabled timeout rule unexpectedly emitted an alert");
    AlertConfig quiet = recovery_only;
    quiet.sound_enabled = false;
    quiet.visual_enabled = false;
    engine.set_config(quiet);
    stats.record("a", success("a", 10ms));
    alerts = engine.process(cycle(5, base + 4s, target, success("a", 10ms)), stats);
    check(alerts.empty() && engine.emitted_alert_count() == 2 &&
              engine.notification_failure_count() == 2 && sound.calls == 2 && visual.delivered == 2,
          "set_config discarded recovery cooldown or counters");

    const auto reject_invalid = [&](AlertConfig invalid, const char* why) {
        bool threw = false;
        try {
            engine.set_config(invalid);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, why);
        check(same_config(engine.config(), quiet) && engine.emitted_alert_count() == 2 &&
                  engine.notification_failure_count() == 2 && sound.calls == 2 && visual.delivered == 2,
              "invalid set_config changed configuration, counters, or notification history");
    };
    AlertConfig bad = quiet;
    bad.cooldown = -1ms;
    reject_invalid(bad, "negative cooldown must be rejected by set_config");
    bad = quiet;
    bad.rules.packet_loss_percent = std::numeric_limits<double>::quiet_NaN();
    reject_invalid(bad, "NaN packet loss must be rejected by set_config");
    bad = quiet;
    bad.rules.average_jitter = -1ms;
    reject_invalid(bad, "negative jitter threshold must be rejected by set_config");
}

void test_system_sound_notifier_direct_play_signature() {
    static_assert(std::is_same_v<decltype(std::declval<SystemAlertSoundNotifier&>().play()), bool>,
                  "play() must remain directly callable without an AlertEvent");
    static_assert(noexcept(std::declval<SystemAlertSoundNotifier&>().play()),
                  "direct sound playback must remain noexcept");
    // Intentionally do not call play(): the Windows implementation invokes MessageBeep.
}

void test_config_validation() {
    auto expect_invalid = [](AlertConfig config) {
        bool threw = false;
        try {
            AlertEngine engine(config);
            (void)engine;
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, "invalid alert configuration must be rejected");
    };
    AlertConfig negative_cooldown;
    negative_cooldown.cooldown = -1ms;
    expect_invalid(negative_cooldown);
    AlertConfig bad_loss;
    bad_loss.rules.packet_loss_percent = 101.0;
    expect_invalid(bad_loss);
    AlertConfig negative_jitter;
    negative_jitter.rules.average_jitter = -1ms;
    expect_invalid(negative_jitter);
}
}

int main() {
    try {
        test_consecutive_timeout_rule_and_cooldown();
        test_packet_loss_and_jitter_rules();
        test_connection_recovery_and_reset();
        test_independent_channels_and_isolated_failures();
        test_concurrent_processing_is_thread_safe();
        test_forget_target_is_scoped_and_preserves_emitted_history();
        test_set_config_preserves_offline_cooldown_and_counters();
        test_system_sound_notifier_direct_play_signature();
        test_config_validation();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
