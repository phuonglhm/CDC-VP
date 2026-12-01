# Camera on VP_FX1_V3.0: CSI-2 RX, D-PHY and the VP camera sensor

`fx1_soc --camera` adds a camera path to the FX1 SoC VP:

```
firmware ──I2C0──► camera sensor model ──D-PHY TX──► D-PHY RX (detailed model)
                                                        │
                       DDR ◄── MIPI_DMA ◄── CSI-2 RX controller ──► PLIC source 7
```

Without `--camera` the platform is unchanged except for I2C0, which is always
present (no device answers on it). `fx1_soc --version` reports whether the
binary contains the camera.

## Map

| Block | Base | IRQ | Header |
|---|---|---|---|
| CSI-2 RX controller (CSR) | `FX1_MIPI_CSR_BASE` 0x1104_0000 | `FX1_IRQ_MIPI` 7 | `include/fx1_csi2/fx1_csi2_regs.h` |
| I2C0 host | `FX1_I2C0_BASE` 0x1003_0000 | `FX1_IRQ_I2C0` 9 | `drivers/camera/fx1_i2c.h` |
| Camera sensor | I2C0, 7-bit address 0x10 | — | `drivers/camera/fx1_ccs_sensor.h` |

All registers take 32-bit accesses. The CSI-2 RX DMA writes DDR as bus master
`MIPI_DMA`; firmware hands it two buffer sides (ping-pong) and gets each one
back with an interrupt.

## Software

| File | What it is |
|---|---|
| `drivers/csi2/fx1_csi2_drv.c`, `include/fx1_csi2/fx1_csi2_drv.h` | reference CSI-2 RX driver (C99, HAL based): probe, D-PHY start, DMA, buffers, interrupts, faults |
| `drivers/camera/fx1_csi2_hal_mmio.[ch]` | its MMIO HAL for this SoC |
| `drivers/camera/fx1_i2c.[ch]` | I2C0 host driver: one transaction per call, waited for by polling within its budget (completion from the controller, or from PLIC source 9 in interrupt mode); at the budget the transaction is aborted and the bus left idle (`FX1_I2C_ETIMEOUT`) |
| `drivers/camera/fx1_ccs_sensor.[ch]` | sensor driver: probe, mode, stream on/off, software reset, frame count, and `fx1_ccs_pattern()`, the pixel formula of the built-in image |
| `camera/` | the camera examples (below) and their shared code `camera.[ch]` |
| `drivers/camera/fx1_camera.[ch]` | camera manager: sensor → CSI-2 RX DMA → ISP → NV12 on top of the drivers above and the ISP driver (below) |
| `drivers/camera/fx1_isp_hal_mmio.[ch]` | MMIO HAL of the ISP driver for this SoC |
| `camera_isp/` | camera → ISP examples (below), `cam_isp.[ch]`, and `camera_isp_golden.h`: the ISP profiles (basic) and the expected NV12 CRCs from the stand-alone ISP model |
| `app/cmd_camera.c` | the FreeRTOS CLI's `camera` commands (below) |

Bring-up order (as `camera/camera.c` does it):

1. I2C0 open; sensor probe (`model_id` 0xF1C5); sensor mode (standby).
2. CSI-2 RX probe; D-PHY start with the sensor's lane count; AXIS path off;
   `EXPECTED_RESOLUTION` = height << 16 | width; DMA configured (sides and
   `meta_area_size`, see the IP 1.2.0 section) and started;
   interrupts enabled at the controller and at the PLIC (source 7).
3. Sensor stream on. Each frame ends with `BUF_DONE_OK` (or `BUF_DONE_ERR`)
   on a side; read it, then release the side.
4. Stream off: the frame in progress still completes; then stop the DMA.

## CSI-2 RX IP 1.2.0: what changed for firmware

The controller is IP 1.2.0 (`IP_VERSION` 0x0001_0200, register map of the
CSR v1.4 workbook). The driver accepts exactly this version
(`fx1_csi2_probe` returns `FX1_CSI2_ENODEV` otherwise): firmware built for
IP 1.1.0 does not run unchanged.

- **DMA layout.** One buffer side occupies `2 × (size + meta_area_size)`
  bytes from its base: RAW channel 0 at `base`, RAW channel 1 at
  `base + size` (reserved on a single-exposure sensor), the metadata record
  of channel 0 at `base + 2·size`, of channel 1 after it.
  `fx1_csi2_dma_cfg.meta_area_size` is at least `FX1_CSI2_META_AREA_MIN`
  (0x80); `fx1_csi2_meta_area_size(emb_bytes)` gives a 64-byte aligned value
  for a largest embedded payload. `fx1_csi2_buffer_span()` gives the span;
  the driver refuses overlapping sides and sides past 4 GiB.
- **Metadata.** Each completed side carries a 9-word record per channel
  (frame_id, Frame Start timestamp in ns, line and byte counts, embedded
  counters, error summary). `fx1_csi2_meta_read()` decodes one;
  `fx1_csi2_meta_offset()` gives its offset. The camera manager copies the
  record into `fx1_camera_frame.meta` when the side completes
  (`meta_valid`), so it stays the frame's record after the side is reused;
  the CLI prints it (`meta:` line).
- **Completion.** `frame_received` is raised at the capture's end, before
  the side's last DMA response. A side is complete when it reads
  `SW_OWNED_VALID` / `SW_OWNED_ERROR` (or with `BUF_DONE_OK` / `BUF_DONE_ERR`);
  never use `frame_received` as "the data is in DDR".
- **Stream path.** `STREAM_CONFIG.stream_format`: 0 = packed, 1 = RAW16
  (reset 0x1, enabled and packed). `fx1_csi2_stream_follow_dma_drop()`
  selects whether a capture the DMA drops (no free side) is also skipped on
  the stream.
- **Resets.** `CORE_STATUS.reset_in_progress` is `soft_reset` or the D-PHY
  reset sequence only; the writes still in flight are reported by
  `DMA_STATUS.dma_busy`. `fx1_csi2_soft_reset()` waits for both and clears
  `IRQ_STATUS` after the reset tail; `fx1_csi2_full_reset()` is refused
  (`FX1_CSI2_ESTATE`) while `dma_busy` = 1. Events in the 256 sys_clk cycles
  after a reset are not recorded.
- **Interrupts.** `IRQ_STATUS.stop_state` (bit 11) is the clock lane
  entering Stop State, not a data lane. `PHY_STATUS.cl_ulps` (bit 1) is set
  from clock-lane ULPS entry until Mark-1; `cl_ulps_line` (bit 3) stays set
  until the clock lane is back in Stop State. On this VP `cl_ulps` comes from
  a PHY signal the delivered PHY macro does not export (VP integration
  deviation, D74): do not rely on it for silicon until the PHY owner confirms.
- **Bring-up step 13.** After the sensor is told to stream, call
  `fx1_csi2_wait_stream_ready(dev, timeout_us)`: it waits for the HS clock
  (`PHY_STATUS.cl_rxclkactivehs`) and confirms `active_lanes_applied` =
  `active_lanes` (MAS14 B1592). `FX1_CSI2_ETIMEDOUT`: no HS clock;
  `FX1_CSI2_ELANES`: the lane count was not confirmed. With a non-continuous
  clock lane the first HS burst can come a frame period after stream-on: give
  it the frame period plus the sensor's start-up, not a fixed 2 ms. The camera
  manager does this in `fx1_camera_start` (two frame periods + 1 ms) for the
  sensor; the TPG skips it.
- **Direct path with the RAW dump.** A capture the CSI DMA refuses (no free
  side) still reaches the ISP whole when `stream_follow_dma_drop` = 0 and is
  published (no dump; `FRAME_DROP_COUNT` and IRQ 14 count the refusal); with
  `stream_follow_dma_drop` = 1 it is skipped whole and never published.
- **FX1 build parameters.** `DMA_ATTR.max_outstanding` reads **1** on
  fx1_soc: the CSI DMA (RAW and metadata writes) has one write in flight. The
  CSI-2 component's default is 8; FX1 uses 1 because its single DDR port and
  DDR-fetching CPU are starved by more (the ISP DMA is not limited). The
  sensor model's clock lane is non-continuous by default (a VP deviation from
  the MAS, for host speed); `fx1_soc --camera-clock continuous` selects the
  MAS behaviour (about five times slower to simulate).

## Camera manager (`drivers/camera/fx1_camera.h`)

`probe` → `configure` (sensor mode, D-PHY, CSI-2 DMA in RAW16, ISP geometry,
profile and buffers) → `start` → `poll` / `dequeue` / `release` → `stop`.
The application's trap handler calls `fx1_camera_csi_isr()` for source 7 and
`fx1_camera_isp_isr()` for source 3 (ISP).

- Only CSI-2 buffers that completed without error go to the ISP; an error
  buffer is released at once and counted.
- RAW12 is zero-copy: the manager writes the CSI-2 side's address into
  `IDMA_BUF_ADDR` of the ISP input slot about to be armed, and gives the side
  back when that slot's `IDMA_BUF_VALID` is clear and no IDMA read error is
  pending (a read error also clears VALID, and recovery reads the same input
  again). **Open item:** this register write is outside the ISP driver; it is
  to be confirmed by the ISP owner (or replaced by an ISP driver API).
- RAW10 is staged: each 16-bit sample << 2 (ISP container bits [11:2]) into a
  staging buffer; the CSI-2 side is released after the copy.
- Outputs come back in order with their capture number and CSI-2 FRAME_ID
  (`fx1_camera_frame`). While the application holds an output, the next
  frame does not go to the ISP; with both CSI-2 sides held the receiver drops
  frames (counted).
- ISP DMA errors: an optional `isp_error_hook` lets the application repair the
  cause (`fx1_camera_set_output`), then the manager recovers; lost frames are
  counted.
- `fx1_camera_stop(cam, timeout_us)` returns within `timeout_us +
  FX1_CAMERA_STOP_SLACK_US` (200 µs). It stops the sensor (written and read
  back), the CSI-2 DMA (aborted if the capture in flight does not end) and the
  ISP, and cancels what is left in the pipeline (`stats.stop_cancelled`);
  outputs the application dequeued stay readable until the next configure.
  `FX1_CAMERA_ESENSOR`: the sensor did not confirm standby; the CSI-2 RX and
  the ISP are stopped, the manager is in state 3, call stop again once I2C
  answers (configure is refused until then). `FX1_CAMERA_ETIMEOUT`: the
  CSI-2 DMA did not stop, state unchanged. Stop also cleans up state 1: a
  `fx1_camera_start` that failed (for example the sensor's stream-on write)
  leaves the manager configured, possibly with the CSI-2 DMA started.

### Direct path (`cfg.path = FX1_CAMERA_PATH_DIRECT`)

VP-only: the CSI-2 RX AXI4-Stream feeds the ISP through its stream ingress
(VP block `ISP_INGRESS` at 0x1105_0000, driver
`include/fx1_isp/fx1_isp_ingress_drv.h`); the CSI-2 RX DMA and the ISP IDMA
stay off, no RAW is written to or read from DDR. The default is the memory
path above; the path is chosen at `configure` (state 0: stop before
switching).

- The CSI-2 stream path runs in RAW16; RAW10 is native in the ISP
  (`COMMON_INPUT_FORMAT` depth 10), no shift, no staging. `csi_side`,
  `staging` and `capture_hook` are not used.
- A frame is published only when its ingress context entry is READY with
  outcome OK and the output carrying the entry's TAG is DONE. The frame
  carries the 64-bit capture sequence (`capture_seq`, `capture` = its low 32
  bits), CSI-2 FRAME_ID, epoch, FS timestamp and ISP frame ID; `csi_side` is
  `FX1_CAMERA_NO_SIDE`, `zero_copy` and `isp_in` are 0 (no RAW side). Any
  other outcome (CSI dropped, missing FE, invalid stream, reset, ISP failed)
  is counted in `stats.direct_failed[outcome]`; its output goes back unread.
- While the application holds every output the ingress drops new frames at
  their SOF (no output credit, TREADY stays 1: the sensor is never paused).
- An ODMA error: the frame ends ISP_FAILED, the ISP recovers by itself, the
  manager arms the outputs again.
- Stop: sensor standby (as above, ESENSOR / state 3 included), the ingress
  back to SOURCE memory, ISP stop, the CSI-2 stream path off, context entries
  left counted in `stop_cancelled`. A capture the sensor left without FE
  just before it stopped has no terminal: stop ends it with one CSI-2 soft
  reset (`stats.stop_csi_resets`; the frame is not published). Until the
  ingress is drained and back to SOURCE memory, stop returns
  `FX1_CAMERA_EBUSY` with the state unchanged: call it again. Until then
  only stop proceeds: start, the TPG frame and capture are refused, nothing
  is published or armed. State 0 / 3 means the pipeline is stopped.

## The sensor model

A VP model, not a commercial sensor: a subset of the MIPI CCS registers
(model_id, frame_count, mode_select, software_reset, csi_data_format RAW10 /
RAW12, csi_lane_mode, frame/line length, x/y output size), 16-bit index,
big-endian values, auto-increment. A frame once started is sent whole; a stop
(stream off or software reset) takes effect at its end and the sensor then
stops even if streaming is requested again meanwhile. Frame numbers restart at
1 after a software reset. The clock lane goes to LP-11 between frames.

Pixels come from a built-in image, `(x*37 + y*101 + f*53 + 5) mod 2^bits`
(f = frame number), or from `--camera-raw FILE`: 16-bit little-endian samples,
W x H per frame at the mode firmware sets, repeated. An empty or odd-length
file is refused at start-up; a file that does not hold a whole number of frames
of the mode gives no frame (the sensor stays in standby).

## Examples (`make camera`, `test/VP_FX1_V3.0/run_vp.sh camera`)

All 64x16, frames checked pixel by pixel against `fx1_ccs_pattern()`.

| Example | Shows |
|---|---|
| `camera_raw10` | RAW10, 4 lanes, packed RAW10 in DDR, 3 frames |
| `camera_raw12` | RAW12, 2 lanes, RAW16 right-aligned in DDR, 3 frames |
| `camera_recover` | no free buffer (a frame dropped, capture resumes), sensor software reset mid-stream, DMA stop and restart while streaming |
| `camera_decerr` | a buffer side at an unmapped address: DECERR contained to its frame, recovery by reprogramming |
| `camera_slverr` | a DDR write error (run with `--ddr3-ecc off --ddr3-fault 6200:write-result:1`): SLVERR on frame 2, recovery |
| `camera_i2c_irq` | the I2C driver in interrupt mode |
| `camera_i2c_timeout` | I2C budgets: write and read aborted at their budget, bus recovered at once, both modes |

Camera → ISP (`run_vp.sh camera-isp`): `camera_isp_raw12` (4 lanes,
zero-copy) and `camera_isp_raw10` (2 lanes, staged), eight frames each through
the camera manager; every NV12 must equal the stand-alone ISP model's for its
sensor frame number (`camera_isp_golden.h`).

The FreeRTOS CLI (`run_vp.sh camera-cli`, or interactively:
`run_vp.sh interactive 5000 --camera`, then `fx1_console.sh 5000` in a second
terminal; `--camera-raw FILE` feeds the sensor from a file; `help` prints the
usage) has:

| Command | Does |
|---|---|
| `camera probe` | CSI-2 RX identity, sensor `model_id`; `camera: absent` without `--camera` |
| `camera mode [W H BITS LANES]` | set or show the mode (default 64 32 12 4, up to 3840x2160) |
| `camera source [sensor\|tpg]` | sensor through the D-PHY, or the CSI-2 RX test pattern generator (fast at any size) |
| `camera path [memory\|direct]` | memory (CSI-2 DMA → RAW sides → ISP IDMA, default) or direct (CSI-2 AXI4-Stream → ISP stream ingress, no RAW in DDR); while idle; capture lines then show the capture's epoch and ISP frame, `direct`, `raw n/a`; `camera status` adds the context outcomes and the ingress drops |
| `camera start` / `camera stop [US]` | start (takes the ISP: `isp selftest`/`isp run` are refused meanwhile); stop within US (default 24000) + 200 µs, `OK` / `ESENSOR` / `ETIMEOUT` / `EBUSY` (stop again) |
| `camera capture N [crc]` | N frames: metadata, RAW spot check, NV12 CRC against the golden (NV12 up to 1 MiB, or with `crc`: a 4K CRC takes about ten minutes of host time); without the CRC, TPG 4K is spot-checked on 32 Y and 32 UV bytes of the golden; refused while a stop is pending (`camera stop` again) |
| `camera status`, `camera recover` | counters and state; stop + sensor software reset + configure + start |

Golden: sensor 64x32 RAW12 / RAW10 frames 1..64 since the last sensor reset,
TPG 640x480 and 3840x2160 RAW12. The script `test/VP_FX1_V3.0/cli_camera.txt`
probes, captures 64x32 RAW12 and RAW10 frames against the golden and stops;
`test/VP_FX1_V3.0/cli_camera_direct.txt` (`run_vp.sh camera-direct-cli`) does
the same on the direct path, then captures on the memory path again. Both
print the session's key lines and `CAMERA CLI PASS` / `CAMERA CLI FAIL` (the
firmware's verdict, also the exit status); the full session is in
`build/VP_FX1_V3.0/camera-cli.log` / `camera-direct-cli.log`.

`camera_slverr` relies on its timing: the fault time is chosen inside frame
2 for this image (see the comment at the top of `camera/slverr.c`); a changed
image needs a new time.

## Bandwidth benchmark (`make camera-bw`, `run_vp.sh camera-bw`)

This benchmark measures the direct path on the VP:
sensor → detailed D-PHY → CSI-2 RX → AXI4-Stream → ISP → ODMA → DDR (NV12).

The run setup:
- 64x32 frames; RAW12 on 4 lanes, RAW10 on 2 lanes.
- The sensor runs from its own timing: line_length 2000 × frame_length 3333 pixel clocks at 200 MHz, i.e. 30.003 FPS requested. The firmware never triggers a frame.
- `camera_isp/bw.c` runs bare metal through the camera manager. Inside the measurement window it only dequeues and releases each frame: no CRC, no printing.
- The window is marked by a VP-only register, SIM_CTRL `0xC`. The simulator observes the run with `--bw-report`.

The report reads its numbers from that event log. The NV12 check uses the VP's backdoor dump of each output, compared with the golden.

```bash
make -C sw/bootloader/sources/VP_FX1_V3.0 camera-bw
sw/bootloader/test/VP_FX1_V3.0/run_vp.sh camera-bw raw12 batch          # about 5 min of host time
sw/bootloader/test/VP_FX1_V3.0/run_vp.sh camera-bw all both --out /tmp/bw # all four: about 1.5 h
sw/bootloader/test/VP_FX1_V3.0/run_vp.sh camera-bw --report /tmp/bw --frames # print again, no run
```

There are two kinds of window:
- **batch**: the first 4 captures after START. The report gives bytes per frame at each boundary and the latency of each capture, with the drain of the set included. It is not a rate.
- **steady**: after 2 warm-up frames, the fixed interval [START, STOP) over 32 frames. The report gives MB/s at each boundary, the input and output FPS, AXIS occupancy and stalls, DDR peaks in 100 µs and 1 ms buckets, the outstanding transactions at the window edges, and the latency. The drain after STOP is not counted.

Reading the report:
- `MEASURED` numbers come from the simulation. `ESTIMATED` numbers come from the geometry and the configured timing. `N/A` means not observed: CPU, DMI and SYS_DMA traffic, and packet or PHY overhead.
- Rates use simulated time, never host time.
- The DDR table covers the camera DMA masters only (MIPI_DMA, ISP_IDMA, ISP_ODMA). It is not the platform's total DDR traffic.
- The link-payload rows are the same data on different links. Do not add them up.
- The report ends with a `VERDICT`. `PASS` means a nominal benchmark result, under all of these conditions:
  - the simulator and the firmware both passed;
  - the RAW bits (from the received data type) and the geometry (from the outputs) agree with the selected format, and with the firmware's own configuration lines in the UART log;
  - a batch has all N captures after START, and every one is good;
  - every capture of a steady window is good;
  - the window counters are present, belong to this window, and equal the captures' bytes;
  - every measured per-frame volume equals its estimate.

  Otherwise the table is still printed, titled `FAILED RUN OR INCONSISTENT DATA`, each reason is listed, and `run_vp.sh` ends with `CAMERA BW FAIL` and a non-zero exit status. Lanes and profile are configured values and are shown as unverified.

These are numbers of the VP timing model at a small test size: about 0.09 MB/s of NV12 at 64x32 and 30 FPS. They check the measurement. They are not silicon figures and not a production camera load. The event log's schema and the checker are described in `bw_report.py` and `check_bw_report.py`, next to `run_vp.sh`.

## Cost

The D-PHY RX is a detailed model (netlist level). A 64x32 frame costs several
seconds of host time; each example takes one to three minutes. Keep camera
images small; a 640x480 frame through this PHY takes minutes.

## Provenance

The D-PHY RX model (`mipirxphy`) was converted to SystemC from RTL, gate-level
netlists and analog behavioural models. Its supplier, owner and original
licence are not confirmed; see `licenses/THIRD_PARTY.md` (provenance pending).
