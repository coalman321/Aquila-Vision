# basler_driver

ROS 2 driver for Basler **USB3 Vision** cameras (ace, ace 2, boost, dart USB), built on
[Aravis](https://github.com/AravisProject/aravis) instead of Basler's Pylon SDK, which Bazel can't fetch.

It replaces [pylon-ros-camera](https://github.com/coalman321/pylon-ros-camera/tree/humble)'s
`pylon_ros2_camera_wrapper`, which needs Pylon. That driver's startup parameters keep their names,
types and defaults here, so a launch file written for it only needs the package and executable renamed
to `basler_driver` (as [application.prod.py](../../camera_app/camera_webserver/launch/application.prod.py)
now does). Some things are deliberately different:

- **Camera settings are parameters.** Everything the original changed through `set_*` services is a
  ROS parameter here, applied live with `ros2 param set`. The `set_*`, `get_*` and `*_pfs` services,
  the `grab_images_*` actions and the `current_params` topic are gone.
- **USB only.** No GigE (PTP, action commands, packet statistics, `gige/*` parameters) and no blaze ToF.

```sh
bazel run //drivers/basler_driver:basler_driver -- \
    --ros-args -p device_serial:=40123456 -p image_encoding:=rgb8 -p frame_rate:=30.0
ros2 param set /basler_driver exposure 4000.0
```

## How it grabs

As in the original, the camera runs in software-trigger mode: every tick of a `frame_rate` timer fires a
software trigger, waits for that frame, and publishes it. Nothing is grabbed while no one subscribes.

The node is a `basin::node_core::NodeCore`: it sends process heartbeats on the core tick (`core.tick_period`,
0.1 s by default), and frames don't depend on that tick. While there is no usable camera — not found at
startup, found but impossible to configure or start, or unplugged (Aravis reports `control-lost`) — the tick
raises a `basler_driver/camera_disconnected` fault and tries to open it every 2 s, without blocking the node.
The node never shuts itself down over the camera. Once it is back, every setting made at launch or since,
including while it was missing, is re-applied.

## Faults

Sent on `/state/fault_report` under fault system `basler_driver`. Each holds while its condition does and
lapses about a second after it clears; the description says why.

| Fault | Raised while |
| --- | --- |
| `camera_disconnected` | There is no usable camera (see above). |
| `camera_read_failed` | A frame was asked for and didn't come back whole: trigger or frame timeout, incomplete buffer, lost connection. Held for at least two frame periods. Only checked while frames are being grabbed (someone subscribes and `sleeping` is false). Waiting on an external trigger doesn't count. |
| `clock_not_synced` | [Camera timestamps](#timestamps) are in use but the camera's clock hasn't been read yet, so frames keep the host clock's stamp. The clock is read on the tick too, so this clears without subscribers. |
| `no_intrinsic_calibration` | The camera is connected but no calibration was loaded from `camera_info_url` (unset, or it failed to load). |

A brightness search (setting `brightness`) still blocks the node for up to `exposure_search_timeout` (15 s
more for targets above 204), long enough for a launch watchdog to time it out.

## Timestamps

With `timestamp_source: camera` (the default), each image is stamped with the camera's own timestamp of the
frame, translated into ROS time, rather than the time the driver happened to ask for it.

USB3 cameras can't sync their clock over PTP, and their counter starts at zero at power-up, so the driver
measures the relationship itself. Every `clock_sync_period` it latches the camera's counter
(`TimestampLatch`, `TimestampLatchValue`) `clock_sync_samples` times, reading the ROS clock just before and
after each latch, and keeps the reading with the quickest round trip. A line fitted through the last 30
readings gives the offset between the two clocks and the camera crystal's drift. Each frame's timestamp, from
its USB3 Vision leader, is mapped through that line. Readings happen between frames, before a software
trigger, and cost a few milliseconds a second.

The stamps are in the node's ROS clock, so they are only as good as the host's own clock (synced by
`//basin/timesync` where that runs). If the camera's clock and the line disagree by more than 5 ms (the camera
restarted, or the host clock was stepped), the driver starts measuring again. `/diagnostics` reports the
source in use, the drift in ppm, how far readings sit from the line, the latch round trip and how many times
it started over.

Frames fall back to the host clock (the ROS time just before the driver triggers or waits for the frame) with
`timestamp_source: host`, when the camera has no timestamp latch, or when the node runs on simulated time.

## Topics

| Topic | Type | |
| --- | --- | --- |
| `~/image_raw`, `~/camera_info` | `sensor_msgs/Image`, `CameraInfo` | Through `image_transport`. |
| `~/image_rect` | `sensor_msgs/Image` | Only when `camera_info_url` loads a calibration. |
| `~/status` | `basler_driver_msgs/ComponentStatus` | When `enable_status_publisher`. |
| `/diagnostics` | `diagnostic_msgs/DiagnosticArray` | Connection, temperature, stream statistics, calibration. |

## Services (`std_srvs/Trigger`)

`~/execute_software_trigger`, `~/save_user_set` and `~/load_user_set` (the user set named by
`user_set_selector`), `~/reset_device`, `~/start_grabbing`, `~/stop_grabbing`. Loading a user set
refreshes the parameters to the camera's new values.

## Parameters

Set only at launch: `camera_frame`, `device_user_id`, `device_serial` (which camera; the first Basler USB
camera found if both are empty), `camera_info_url`, `startup_user_set` (`Default`, `UserSet1`..`3` or
`CurrentSetting`), and the [timestamp](#timestamps) settings `timestamp_source` (`camera` or `host`),
`clock_sync_period` (seconds, default 1) and `clock_sync_samples` (default 5).

Applied live:

| Parameter | |
| --- | --- |
| `frame_rate` | Hz; `-1` for the camera's maximum. |
| `image_encoding` | ROS encoding (`mono8`, `rgb8`, `bayer_rggb8`, `mono16`, ...); the camera's pixel formats are logged at startup. |
| `exposure` | Microseconds. Turns auto exposure off. |
| `gain` | Fraction (0..1) of the camera's gain range. Turns auto gain off. |
| `gamma` | |
| `brightness` | Target mean intensity (0..255), reached with the camera's auto functions and a binary exposure search. Ignored at launch when both `exposure` and `gain` are given. |
| `exposure_auto`, `gain_auto`, `brightness_continuous` | Which of exposure and gain the brightness search may vary, and whether the camera keeps adjusting them afterwards. |
| `auto_exposure_upper_limit`, `exposure_search_timeout`, `downsampling_factor_exposure_search` | Brightness search limits. |
| `binning_x`, `binning_y` | 1..32, as far as the camera allows. |
| `roi.x_offset`, `roi.y_offset`, `roi.width`, `roi.height` | Pixels; a 0 width or height means the full sensor. |
| `shutter_mode` | `rolling`, `global`, `global_reset`, or empty to leave it alone. |
| `white_balance_auto` | 0 = Off, 1 = Once, 2 = Continuous. |
| `white_balance_ratio_red`, `_green`, `_blue` | Setting any of them turns `white_balance_auto` off. |
| `grab_strategy` | 0 = OneByOne, 1 = LatestImageOnly, 2 = LatestImages. |
| `max_num_buffer`, `output_queue_size`, `max_transfer_size` | Stream buffers; `output_queue_size` is for grab strategy 2. |
| `grab_timeout`, `trigger_timeout` | Milliseconds. |
| `sleeping` | Stop publishing while true. |
| `trigger_selector` | Which trigger the `trigger_*` parameters configure (default `FrameStart`). |
| `user_set_selector` | The user set the save/load services act on. |
| `pfs_file` | A feature file (`Name<TAB>Value` lines, as Pylon Viewer saves them) loaded into the camera when set. |
| `enable_status_publisher` | |

Declared only when the connected camera has the feature, defaulting to its current value. Each parameter's
description lists the values the camera accepts:

| Parameter | GenICam feature |
| --- | --- |
| `reverse_x`, `reverse_y` | `ReverseX`, `ReverseY` |
| `black_level` | `BlackLevel` |
| `pgi_mode`, `demosaicing_mode`, `noise_reduction`, `sharpness_enhancement` | `PgiMode`, `DemosaicingMode`, `(Bsl)NoiseReduction`, `(Bsl)SharpnessEnhancement` |
| `light_source_preset` | `(Bsl)LightSourcePreset` |
| `sensor_readout_mode` | `SensorReadoutMode` |
| `acquisition_frame_count` | `AcquisitionBurstFrameCount` |
| `trigger_mode`, `trigger_source`, `trigger_activation`, `trigger_delay` | `Trigger*` of `trigger_selector`. Turning `trigger_mode` off makes the camera free-run. |
| `user_set_default` | `UserSetDefault` |
| `device_link_throughput_limit_mode`, `device_link_throughput_limit` | USB bandwidth limit |
| `chunk_mode_active`, `chunks.<Chunk>` | `ChunkModeActive`, `ChunkEnable`. Not needed for [timestamps](#timestamps). |
| `lines.<Line>.mode`, `.source`, `.inverter`, `.debouncer_time` | `Line*` of each `LineSelector` entry |
| `user_outputs.<UserOutput>` | `UserOutputValue` of each `UserOutputSelector` entry |
| `timers.<Timer>.duration`, `.trigger_source` | `Timer*` of each `TimerSelector` entry |

A rejected value (out of range, not an entry the camera offers, or not writable while grabbing) fails the
`ros2 param set` with the camera's reason, and the parameter keeps its old value.

## Differences from pylon-ros-camera worth knowing

- `.pfs` files hold each feature's value under its current selector only. Pylon also saves the
  selector-dependent values (each line, each balance ratio).
- `image_encoding: mono16` uses `Mono16` when the camera has it, not only `Mono12`.
- There is no `get_statistic_resynchronization_count` equivalent: Aravis doesn't report USB resynchronizations.
- Not yet run against a real Basler camera. The tests use Aravis' simulated camera
  (`bazel test //drivers/basler_driver:basler_driver_node_test`).
