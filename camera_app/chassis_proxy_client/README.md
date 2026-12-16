# chassis_proxy_client

UDP bridge between this vision stack and the roboRIO, originally vendored from
[MW-Lib](https://github.com/FRC-Team-4143/MW-Lib)'s `src/main/cpp/chassis_proxy_client` and Bazel-only
(no `package.xml`/`CMakeLists.txt`). This is now the only copy; MW-Lib keeps the roboRIO side
(`com.marswars.proxy_server`) and the shared message definitions.

`proxy_client` (`//camera_app/chassis_proxy_client:proxy_client`) sends detections, camera info and tag
solutions to the roboRIO and receives match info, auto-snapshot requests and clock sync. The
[daemon launch](../camera_webserver/launch/daemon.prod.py) starts it as package `chassis_proxy_client`.

`bazel build //camera_app/chassis_proxy_client/...` and `bazel test //camera_app/chassis_proxy_client/...`

## Wire protocol

Each UDP datagram is one protobuf `chassis_proxy.v1.Envelope`. Its definition lives in MW-Lib
(`src/main/proto/chassis_proxy/v1/`: `envelope.proto`, `core.proto` for the shared types, and one
file per payload type), which the roboRIO's `ProxyServerThread` builds with QuickBuffers. This
build fetches MW-Lib at the release tag pinned by the `mwlib` `http_archive` in
[MODULE.bazel](../../MODULE.bazel); [third_party/mwlib](../../third_party/mwlib/) builds the C++
classes from it (`@mwlib//:chassis_proxy_cc_proto`).

To change the protocol:

1. Edit the `.proto` files in MW-Lib, following the rules in `envelope.proto`'s header comment,
   and update its golden frames in `src/test/resources/chassis_proxy/`. MW-Lib's Java tests and
   `:udp_server_test` here both check against those frames.
2. Release MW-Lib, then bump the tag, `strip_prefix` and `sha256` of `mwlib` in MODULE.bazel.
3. Deploy robot code built against the same MW-Lib release. A receiver drops envelopes whose
   `protocol_version` it doesn't support, and `proxy_client` logs a warning when that happens.

## Differences from upstream

- `BASIN_PARAM(name, var, node)` became `createParam(name, var)`, and tf2's headers are `.hpp`
  (the same Lyrical changes as in [camera_app](../README.md)).
- The hand-rolled binary codecs (`messages/`, `BinIStream`/`BinOStream`) are gone. Messages are
  the protobuf types above, and MW-Lib no longer carries its own copy of this client.
- Detection angles are sent in radians, as the roboRIO side always documented, and detection
  stamps are shifted onto the roboRIO clock by the timesync offset, the same as tag solutions.
- An auto-snapshot stop names the snapshot its start created, by event. Previously each stop was
  given a new timestamped name, which the logger rejected, so auto-snapshots never stopped.
- Clock sync runs through a PI servo ([clock_servo.hpp](include/chassis_proxy_client/clock_servo.hpp))
  instead of overwriting the offset with each response. See [Clock sync](#clock-sync).

## Clock sync

`proxy_client` sends a `TimesyncRequest` every `sync.fast_period_sec` (0.5 s) until the servo locks,
then every `sync.period_sec` (1 s). Each request carries a `req_id`, and a response is used only if
it matches one of the last 8 requests and echoes that request's `client_send`. That drops stale,
duplicate and unsolicited responses.

Each matched round trip goes to `ClockServo`, which:

1. Drops round trips that are negative or over `sync.max_rtt_sec` (50 ms), and ones more than
   `sync.rtt_outlier_margin_sec` (2 ms) above the minimum of the last `sync.rtt_window` (16).
   Those were most likely queued on one leg, which breaks the symmetric-delay assumption. The
   window includes the dropped ones, so a link that stays slower raises the floor and recovers.
2. Steps straight to the measurement on the first sample. After that, an error over
   `sync.step_threshold_sec` (10 ms) is held back, and only `sync.step_confirm_count` (3) of them
   in a row step the offset (the roboRIO clock really jumped).
3. Otherwise runs a PI update: `sync.kp` (0.7) of the error goes into the offset, and
   `sync.ki` (0.3) of the error over the sample interval goes into a drift estimate, clamped
   to `sync.max_drift` (500 ppm).

Outgoing stamps use the offset extrapolated to the stamp itself (`offset + drift * (t - t_sample)`),
not the value at the last sample. The servo reports locked after `sync.lock_count` (4) samples in
a row within `sync.lock_threshold_sec` (1 ms). If samples stop, it keeps extrapolating from the last
offset and drift. `:clock_servo_test` checks convergence, drift tracking
and each rejection against a simulated drifting link.

## Faults

`proxy_client` raises these under fault system `chassis_proxy_client`, re-sent every tick with a 1 s
time of validity, so each clears about a second after its condition does. `send_failed` is
debounced both ways. The last two are for operations that happen irregularly, so they stay raised
from a failure until the next success rather than clearing on a timer:

| Fault | Raised while |
|---|---|
| `robot_link_lost` | No valid envelope has arrived for `link.timeout_sec` (3 s), or the UDP socket is not open. Envelopes with no registered handler still count. If packets are arriving but dropped for a `protocol_version` mismatch, the description says so. |
| `timesync_not_synced` | No sample accepted yet, the newest accepted sample is older than `sync.max_sample_age_sec` (3 s), or the servo has been out of lock for `sync.unlock_settle_sec` (3 s). |
| `send_failed` | Sends to the roboRIO have kept failing (for example, network unreachable) for `send.raise_settle_sec` (0.5 s). It clears once sends have kept succeeding for `send.clear_settle_sec` (1 s). A single result the other way restarts the wait, so one dropped send doesn't raise it and one good send doesn't clear it. Failed messages are dropped instead of the exception taking the node down. |
| `camera_transform_missing` | The last tag solution was dropped because the TF lookup from `robot_base_frame` to the camera frame failed. |
| `snapshot_request_failed` | The last auto-snapshot request failed. That covers: the logging service wasn't available, it rejected the request, there was no reply within `snapshot.timeout_sec` (10 s), a new request arrived before the previous one was answered, or a stop arrived for an event that never started. |

Timesync responses are the roboRIO's only regular traffic (match info and snapshot requests are
sent on events), so a lost link shows up as missing responses. Keep `link.timeout_sec` a few times
`sync.period_sec`. A lost link raises both faults, since sync samples stop too. If the socket fails
to open, the node retries every second. `:proxy_health_test` covers both checks.

## Parameters

The clock sync parameters are under `sync.` and the link timeout under `link.`, so a parameter file
sets them as nested maps:

```yaml
proxy_client:
  ros__parameters:
    sync:
      max_rtt_sec: 0.02
      kp: 0.5
    link:
      timeout_sec: 2.0
    snapshot:
      timeout_sec: 5.0
```
