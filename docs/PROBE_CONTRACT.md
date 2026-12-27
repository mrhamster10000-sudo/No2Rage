# One probe, one terminal result

`ProbeSource::probe(request, stop_token)` returns one result for a nonempty, opaque target ID. The result owns the ID; no lookup or address parsing is implied. Results validate their fields at construction (`std::invalid_argument` on misuse), then expose them read-only.

| Status | Reply latency | Error code | Counts as an attempt |
|---|---|---|---|
| Success | Required, nonnegative | None | Yes |
| Timeout | None | None | Yes |
| Error | None | Nonzero `std::error_code` (category + value) | Yes |
| Cancelled | None | None | No |

Latency is elapsed time to a successful reply, represented by `std::chrono::steady_clock::duration`, not wall-clock time or time spent waiting for a timeout. A missing sample is distinct from zero. Cancellation is neither success nor failure; exclude it from attempt-based statistics. An error counts as an attempt but does not establish packet loss.

`SimulatedProbeSource` repeats its configured outcome without I/O, sleeping, or advancing shared state. Success returns a synthetic 5 ms; Error returns `std::errc::io_error`. The simulator samples the stop token once at entry: an already-requested stop overrides any configured outcome. A later stop does not retroactively change that result or affect a call using a fresh token.
