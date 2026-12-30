#include "mnm/app/alert_diagnostics_model.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace mnm;
using namespace std::chrono_literals;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

MonitoringAlertNotice notice(std::uint64_t sequence, AlertType type = AlertType::PacketLoss,
                             std::string target_id = "a", std::string label = "Alpha (a) 192.0.2.1",
                             std::string message = "Alpha (a) 192.0.2.1: packet loss 50.00%") {
    MonitoringAlertNotice result;
    result.sequence = sequence;
    result.alert.type = type;
    result.alert.target_id = std::move(target_id);
    result.alert.target_label = std::move(label);
    result.alert.message = std::move(message);
    result.alert.occurred_at = std::chrono::steady_clock::time_point{std::chrono::seconds{sequence}};
    return result;
}

DiagnosticFinding finding(DiagnosticCategory category, std::string scope, std::string label,
                          DiagnosticSeverity severity, DiagnosticBasis basis, DiagnosticState state,
                          std::string explanation, int first_sec, int last_sec) {
    DiagnosticFinding result;
    result.category = category;
    result.scope_id = std::move(scope);
    result.target_label = std::move(label);
    result.severity = severity;
    result.basis = basis;
    result.state = state;
    result.explanation = std::move(explanation);
    result.first_seen = std::chrono::steady_clock::time_point{std::chrono::seconds{first_sec}};
    result.last_seen = std::chrono::steady_clock::time_point{std::chrono::seconds{last_sec}};
    return result;
}

MonitoringSnapshot snapshot(std::uint64_t sequence, std::int64_t session_id,
                            MonitoringRunState state, std::uint64_t cycles,
                            std::vector<DiagnosticFinding> diagnostics = {}) {
    MonitoringSnapshot result;
    result.sequence = sequence;
    result.session_id = session_id;
    result.state = state;
    result.cycles_completed = cycles;
    result.diagnostics = std::move(diagnostics);
    return result;
}

void test_queue_order_and_overflow() {
    AlertNoticeQueue queue{3};
    check(queue.empty() && queue.size() == 0 && queue.capacity() == 3 && queue.total_dropped() == 0,
          "new queue state mismatch");
    check(!queue.push(notice(1)) && !queue.push(notice(2)) && !queue.push(notice(3)),
          "filling queue must not drop");
    check(queue.push(notice(4)), "overflow must report a dropped notice");
    check(queue.size() == 3 && queue.pending_dropped() == 1 && queue.total_dropped() == 1,
          "overflow counters mismatch");
    auto drained = queue.drain();
    check(drained.dropped == 1 && drained.alerts.size() == 3 && drained.alerts[0].sequence == 2 &&
              drained.alerts[1].sequence == 3 && drained.alerts[2].sequence == 4,
          "drop-oldest FIFO order mismatch");
    check(queue.empty() && queue.pending_dropped() == 0 && queue.total_dropped() == 1,
          "drain must reset only the pending dropped count");
    auto empty = queue.drain();
    check(empty.alerts.empty() && empty.dropped == 0, "empty drain mismatch");

    const auto batch_dropped =
        queue.push_all({notice(5), notice(6), notice(7), notice(8), notice(9), notice(10)});
    check(batch_dropped == 3 && queue.size() == 3 && queue.pending_dropped() == 3 &&
              queue.total_dropped() == 4,
          "batch overflow counters mismatch");
    drained = queue.drain();
    check(drained.alerts.size() == 3 && drained.alerts[0].sequence == 8 &&
              drained.alerts[2].sequence == 10 && drained.dropped == 3,
          "batch overflow must retain the newest notices in order");

    AlertNoticeQueue zero_capacity{0};
    check(zero_capacity.capacity() == 1 && !zero_capacity.push(notice(1)) &&
              zero_capacity.push(notice(2)) && zero_capacity.size() == 1,
          "zero capacity must clamp to one and drop the oldest");
    drained = zero_capacity.drain();
    check(drained.alerts.size() == 1 && drained.alerts[0].sequence == 2 && drained.dropped == 1,
          "clamped queue content mismatch");
}

void test_alert_feed_state_and_overflow_counts() {
    AlertDiagnosticsModel model{3};
    const auto t1 = std::chrono::system_clock::time_point{std::chrono::seconds{100}};
    const auto t2 = std::chrono::system_clock::time_point{std::chrono::seconds{101}};
    check(model.record_alert(notice(1, AlertType::ConsecutiveTimeouts, "a", "Alpha (a) 192.0.2.1",
                                    "Alpha (a) 192.0.2.1: 3 consecutive timeouts"),
                             t1),
          "first alert rejected");
    check(!model.record_alert(notice(1), t2), "duplicate sequence must be ignored");
    check(model.record_alert(notice(2, AlertType::ConnectionRecovery, "b", "Beta (b) 192.0.2.2",
                                    "Beta (b) 192.0.2.2: connection recovered"),
                             t2),
          "second alert rejected");
    check(!model.record_alert(notice(2), t2), "duplicate alert sequence must be ignored");
    check(model.alerts().size() == 2 && model.total_alerts_received() == 2 &&
              model.alerts()[0].notice.alert.target_label == "Alpha (a) 192.0.2.1" &&
              model.alerts()[0].received_utc == t1 && model.alerts()[1].received_utc == t2,
          "alert feed names/timestamps mismatch");

    check(model.record_alert(notice(3), t2) && model.record_alert(notice(4), t2),
          "bounded feed append rejected");
    check(model.alerts().size() == 3 && model.alerts()[0].notice.sequence == 2 &&
              model.alerts()[2].notice.sequence == 4 && model.total_alerts_received() == 4 &&
              model.trimmed_alerts() == 1,
          "bounded feed must trim the oldest alert and count it");
    check(model.record_alert(notice(5, AlertType::PacketLoss, "a", "Alpha (a) 192.0.2.1",
                                    "Alpha (a) 192.0.2.1: packet loss 50.00%"),
                             t2),
          "repeated alert type with a newer sequence must be retained");
    check(model.alerts().back().notice.sequence == 5 && model.trimmed_alerts() == 2,
          "repeated event or trim count mismatch");

    check(!model.add_dropped_alerts(0), "zero dropped count must not report a change");
    check(model.add_dropped_alerts(4) && model.dropped_alerts() == 4, "dropped count not recorded");
    check(model.add_dropped_alerts(1) && model.dropped_alerts() == 5, "dropped count not accumulated");
    model.reset();
    check(model.alerts().empty() && model.total_alerts_received() == 0 && model.dropped_alerts() == 0 &&
              model.trimmed_alerts() == 0,
          "reset mismatch");
}

void test_mailbox_alert_delivery_into_queue() {
    MonitoringMailbox mailbox;
    mailbox.publish_alert(notice(1));
    mailbox.publish_alert(notice(2));
    mailbox.publish_snapshot(snapshot(1, 7, MonitoringRunState::Running, 1));
    mailbox.publish_alert(notice(3));

    MonitoringMailboxUpdate update;
    check(mailbox.wait_take(update, 0ms), "mailbox wait_take missed pending data");
    check(update.snapshot && update.snapshot->sequence == 1 && update.alerts.size() == 3 &&
              update.alerts[0].sequence == 1 && update.alerts[2].sequence == 3,
          "mailbox alert delivery order mismatch");

    AlertNoticeQueue bridge{2};
    check(bridge.push_all(std::move(update.alerts)) == 1, "bridge overflow count mismatch");
    AlertQueueDrain drained = bridge.drain();
    check(drained.dropped == 1 && drained.alerts.size() == 2 && drained.alerts[0].sequence == 2 &&
              drained.alerts[1].sequence == 3,
          "bridge must retain the newest alerts");
    AlertDiagnosticsModel model;
    model.add_dropped_alerts(drained.dropped);
    for (const auto& item : drained.alerts) {
        check(model.record_alert(item, std::chrono::system_clock::time_point{}),
              "drained alert rejected by model");
    }
    update.snapshot->diagnostics.push_back(finding(
        DiagnosticCategory::HighPacketLoss, "a", "Alpha", DiagnosticSeverity::Warning,
        DiagnosticBasis::Confirmed, DiagnosticState::Active, "Confirmed: packet loss 50.00%.", 1, 1));
    check(model.alerts().size() == 2 && model.alerts()[0].notice.sequence == 2 &&
              model.dropped_alerts() == 1 &&
              model.apply_snapshot(*update.snapshot) && model.active_diagnostics().size() == 1,
          "mailbox snapshot/dropped state mismatch");
    check(!model.apply_snapshot(*update.snapshot), "duplicate snapshot must be ignored");
}

void test_diagnostics_active_cleared_bounds_and_change_detection() {
    AlertDiagnosticsModel model{5, 2};
    const auto active_a = finding(DiagnosticCategory::TargetConnectivity, "a", "Alpha",
                                  DiagnosticSeverity::Warning, DiagnosticBasis::Confirmed,
                                  DiagnosticState::Active, "Confirmed: 2 consecutive failed probes.", 1, 2);
    const auto active_b = finding(DiagnosticCategory::HighPacketLoss, "b", "Beta",
                                  DiagnosticSeverity::Warning, DiagnosticBasis::Confirmed,
                                  DiagnosticState::Active, "Confirmed: packet loss 50.00%.", 1, 2);
    const auto cleared_c = finding(DiagnosticCategory::HighJitter, "c", "Gamma",
                                   DiagnosticSeverity::Warning, DiagnosticBasis::Confirmed,
                                   DiagnosticState::Cleared, "Confirmed: average jitter 120.00 ms.", 1, 1);
    check(model.apply_snapshot(snapshot(1, 7, MonitoringRunState::Running, 2,
                                        {active_a, active_b, cleared_c})),
          "initial diagnostics rejected");
    check(model.active_diagnostics().size() == 2 && model.cleared_diagnostics().size() == 1 &&
              model.active_diagnostics()[0].category == DiagnosticCategory::TargetConnectivity &&
              model.cleared_diagnostics()[0].scope_id == "c",
          "initial active/cleared state mismatch");
    check(!model.apply_snapshot(snapshot(2, 7, MonitoringRunState::Running, 3,
                                         {active_a, active_b, cleared_c})),
          "unchanged repeated findings must not report a change");

    auto updated_a = active_a;
    updated_a.last_seen = std::chrono::steady_clock::time_point{std::chrono::seconds{4}};
    const auto cleared_d = finding(DiagnosticCategory::HighLatency, "d", "Delta",
                                   DiagnosticSeverity::Info, DiagnosticBasis::Probable,
                                   DiagnosticState::Cleared, "Probable: latency elevated.", 3, 3);
    check(model.apply_snapshot(snapshot(3, 7, MonitoringRunState::Running, 4, {updated_a, cleared_d})),
          "updated/cleared diagnostics rejected");
    check(model.active_diagnostics().size() == 1 &&
              model.active_diagnostics()[0].last_seen ==
                  std::chrono::steady_clock::time_point{std::chrono::seconds{4}} &&
              model.cleared_diagnostics().size() == 2 &&
              model.cleared_diagnostics()[0].scope_id == "d" &&
              model.cleared_diagnostics()[1].scope_id == "c",
          "active removal/cleared newest-first mismatch");
    check(!model.apply_snapshot(snapshot(4, 7, MonitoringRunState::Running, 5, {updated_a, cleared_d})),
          "repeated cleared finding must not duplicate or report a change");

    const auto cleared_e = finding(DiagnosticCategory::HighPacketLoss, "e", "Echo",
                                   DiagnosticSeverity::Critical, DiagnosticBasis::Probable,
                                   DiagnosticState::Cleared, "Probable: loss.", 5, 5);
    check(model.apply_snapshot(snapshot(5, 7, MonitoringRunState::Running, 6,
                                        {updated_a, active_b, cleared_e})),
          "reactivated finding rejected");
    check(model.active_diagnostics().size() == 2 &&
              model.active_diagnostics()[1].scope_id == "b" &&
              model.cleared_diagnostics().size() == 2 &&
              model.cleared_diagnostics()[0].scope_id == "e" &&
              model.cleared_diagnostics()[1].scope_id == "d",
          "cleared history bound or reactivation mismatch");
    check(!model.apply_snapshot(snapshot(2, 7, MonitoringRunState::Running, 7, {})),
          "older snapshot sequence must be ignored");
    check(model.apply_snapshot(snapshot(6, 7, MonitoringRunState::Running, 7, {})),
          "disappeared active finding must be removed");
    check(model.active_diagnostics().empty() && model.cleared_diagnostics().size() == 2,
          "removed finding state mismatch");
}

void test_live_settings_snapshot_preserves_diagnostics_and_alert_feed() {
    AlertDiagnosticsModel model{4, 2};
    const auto received = std::chrono::system_clock::time_point{std::chrono::seconds{100}};
    check(model.record_alert(notice(1, AlertType::ConsecutiveTimeouts), received) &&
              model.add_dropped_alerts(1),
          "live settings alert feed fixture rejected");
    const auto active = finding(DiagnosticCategory::TargetConnectivity, "a", "Alpha",
                                 DiagnosticSeverity::Warning, DiagnosticBasis::Confirmed,
                                 DiagnosticState::Active, "Confirmed: two failed probes.", 1, 2);
    const auto cleared = finding(DiagnosticCategory::HighJitter, "c", "Gamma",
                                  DiagnosticSeverity::Info, DiagnosticBasis::Probable,
                                  DiagnosticState::Cleared, "Probable: elevated jitter.", 1, 2);
    auto initial = snapshot(1, 7, MonitoringRunState::Running, 2, {active, cleared});
    check(model.apply_snapshot(initial), "initial live diagnostics snapshot rejected");

    // set_alert_config publishes a newer running snapshot with the same session
    // and cycle count. Configuration-only updates must not resemble a new run.
    auto settings_update = initial;
    settings_update.sequence = 2;
    settings_update.total_alerts = 1;
    settings_update.notification_failures = 1;
    check(!model.apply_snapshot(settings_update),
          "settings-only snapshot unexpectedly changed displayed diagnostics");
    check(model.active_diagnostics().size() == 1 &&
              model.active_diagnostics()[0].scope_id == "a" &&
              model.active_diagnostics()[0].state == DiagnosticState::Active &&
              model.active_diagnostics()[0].explanation == active.explanation &&
              model.cleared_diagnostics().size() == 1 &&
              model.cleared_diagnostics()[0].scope_id == "c" &&
              model.cleared_diagnostics()[0].state == DiagnosticState::Cleared &&
              model.alerts().size() == 1 && model.alerts()[0].notice.sequence == 1 &&
              model.alerts()[0].received_utc == received && model.total_alerts_received() == 1 &&
              model.dropped_alerts() == 1 && model.trimmed_alerts() == 0,
          "live settings snapshot cleared diagnostics, alert history, or counters");

    check(model.record_alert(notice(2, AlertType::ConnectionRecovery, "b", "Beta (b) 192.0.2.2",
                                    "Beta (b) 192.0.2.2: connection recovered"),
                             received + 1s),
          "post-settings alert was not accepted");
    const auto next_cycle = snapshot(3, 7, MonitoringRunState::Running, 3, {active, cleared});
    check(!model.apply_snapshot(next_cycle) && model.alerts().size() == 2 &&
              model.alerts()[0].notice.sequence == 1 && model.alerts()[1].notice.sequence == 2 &&
              model.active_diagnostics().size() == 1 && model.cleared_diagnostics().size() == 1,
          "live settings update disrupted subsequent cycle diagnostics or alert ordering");
}

void test_diagnostics_new_run_and_stop() {
    AlertDiagnosticsModel model;
    const auto active = finding(DiagnosticCategory::SimultaneousFailures, "", "Enabled targets",
                                DiagnosticSeverity::Critical, DiagnosticBasis::Probable,
                                DiagnosticState::Active, "Probable: 2 enabled targets failed.", 1, 1);
    const auto cleared = finding(DiagnosticCategory::TargetConnectivity, "a", "Alpha",
                                 DiagnosticSeverity::Warning, DiagnosticBasis::Confirmed,
                                 DiagnosticState::Cleared, "Confirmed: connection recovered.", 1, 2);
    check(model.apply_snapshot(snapshot(1, 7, MonitoringRunState::Running, 2, {active, cleared})),
          "run 1 diagnostics rejected");

    check(!model.apply_snapshot(snapshot(2, 7, MonitoringRunState::Stopped, 2, {active, cleared})),
          "stopped snapshot of the same diagnostics must not change display");
    check(model.active_diagnostics().size() == 1 && model.cleared_diagnostics().size() == 1,
          "stop must preserve the final diagnostics for review");

    check(model.apply_snapshot(snapshot(3, 7, MonitoringRunState::Running, 0)),
          "new run without diagnostics must clear the panels");
    check(model.active_diagnostics().empty() && model.cleared_diagnostics().empty(),
          "new run must clear active and cleared diagnostics");

    check(model.apply_snapshot(snapshot(4, 7, MonitoringRunState::Running, 1, {active})),
          "second run diagnostics rejected");
    check(model.apply_snapshot(snapshot(5, 8, MonitoringRunState::Running, 1, {cleared})),
          "session change diagnostics rejected");
    check(model.active_diagnostics().empty() && model.cleared_diagnostics().size() == 1 &&
              model.cleared_diagnostics()[0].state == DiagnosticState::Cleared,
          "session change must clear stale diagnostics before loading new ones");

    check(model.apply_snapshot(snapshot(6, 8, MonitoringRunState::Running, 3, {active})),
          "cycle decrease setup rejected");
    check(model.apply_snapshot(snapshot(7, 8, MonitoringRunState::Running, 1, {cleared})),
          "cycle decrease reset rejected");
    check(model.active_diagnostics().empty() && model.cleared_diagnostics().size() == 1 &&
              model.cleared_diagnostics()[0].scope_id == "a",
          "cycle decrease must clear active findings from the prior run");

    model.reset();
    check(model.active_diagnostics().empty() && model.cleared_diagnostics().empty(),
          "reset must clear diagnostics");
    check(model.apply_snapshot(snapshot(1, 9, MonitoringRunState::Running, 1, {active})),
          "post-reset snapshot sequence mismatch");
    check(model.active_diagnostics().size() == 1, "post-reset diagnostics not applied");
}
}

int main() {
    try {
        test_queue_order_and_overflow();
        test_alert_feed_state_and_overflow_counts();
        test_mailbox_alert_delivery_into_queue();
        test_diagnostics_active_cleared_bounds_and_change_detection();
        test_live_settings_snapshot_preserves_diagnostics_and_alert_feed();
        test_diagnostics_new_run_and_stop();
    } catch (const std::exception& error) {
        std::cerr << "alert diagnostics model test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "alert diagnostics model tests passed\n";
    return 0;
}
