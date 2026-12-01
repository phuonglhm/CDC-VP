# CSI-2 RX VP — register contract (CSR14 workbook, IP 1.2.0)

Status: **migration to CSR14 + MAS14 done** (plan
`CSI2_V14_CSR_MAS_MIGRATION_PLAN_20261130`). V0–V8 were reviewed and closed on
2026-12-01; V9 is the release. The field table
in §4 is generated from `FTEL_IP_MIPI_CSI2_RX_CONTROLLER_CSR_V1_4.xlsx`
(SHA-256 `3b219facf866e028e029c32eed101d8fd5c2dc52e24ba8fb123a9702777ae506`)
by `tools/csr_workbook.py --markdown`; do not edit it by hand, regenerate it.
The CSR test oracle comes from the independent parser `tools/csr_oracle.py`
(`tests/data/csr_v14_oracle.json`, `tests/data/csr_v14_table.inc`; CTest
`fx1_csi2_csr_oracle_check`). Behaviour beyond the workbook text follows
[spec_decisions.md](spec_decisions.md) (IDs D.., C.., M.., P..) and the
migration decisions (P1, Q1–Q5, D01–D77, T1–T9 of
`CSI2_V14_DECISIONS_20261130`). Precedence (MAS14 B1556): where a field
description of the workbook and MAS14 differ, the workbook governs.

**Done in V1** (map, access, reset, AXI4-Lite boundary): 56 registers / 211
fields; IP_VERSION 0x0001_0200; META_AREA_SIZE (0xB8) stored; STREAM_CONFIG
reset 0x1, `stream_format` 1 = RAW16, `stream_follow_dma_drop` stored;
DMA_ATTR reset 0xFF0 with `max_outstanding` the RO parameter MAX_OUTSTANDING
(8); TPG `tpg_pattern` / `tpg_cfa_order`; PHY_STATUS `cl_ulps_line` active
high; CORE_STATUS `dt_conflict` sticky; AXI4-Lite IP boundary (`axil_read` /
`axil_write`) separated from the TLM adapter.

**Done in V2** (capture semantics): VC0/VC1 with two capture slots, lead/lag
(vc_exposure_map), SENSOR_EXPOSURES; Record Builder with the 9-word record and
the metadata staging FIFO (written to DDR from V3.2); publication and counters
per CSR14; Error Capture Unit; core_enable 1→0 records (Q1, D48); err_frame_sync
for any long packet outside a frame (D06).

**Done in V3** (DMA, MAS14 Block 13): buffer layout 2 × (R + M) with bits 2:0
ignored; Frame Binder, Pixel Writer, Metadata Writer (record split at the burst
/ 4 KiB limits, Q5), Buffer FSM of Table 6-75/6-76, AXI Engine with
MAX_OUTSTANDING (component default 8; the fx1_soc instance uses 1, D62) and
IDs {stream, buffer}, first-fault latch, sticky dma_overflow; driver
`fx1_csi2_dma_cfg.meta_area_size` and layout helpers.

**Done in V4–V8**:
- V4: TID map, follow-drop, multi-exposure abort, dual-VC TPG.
- V5: reset tail, IRQ clear ack, public/private reset split, IRQ 11 source,
  ULPS (`cl_ulps` is an integration deviation, D74).
- V6–V7: driver, firmware and observer.
- V8: traceability, mutation controls, full CI and package gate; the review
  round of 2026-12-01 added D73–D77.

No IP 1.1.0 behaviour is left in this contract.

## 1. Global rules

| Rule | Value | Ref |
|---|---|---|
| Aperture (IP boundary, `axil_read`/`axil_write`) | 12-bit address; every access to 0x000–0x0FF completes OKAY; 0x100–0xFFF DECERR without effect; address bits [1:0] not decoded, WSTRB selects the bytes written, WSTRB 0 writes nothing (MAS14 Table 6-85, B1520, B1532) | D07, D42 |
| TLM socket (SoC adapter) | maps one TLM access of 1, 2 or 4 bytes inside one word onto one AXI4-Lite beat (byte enables → WSTRB); any other shape SLVERR before any side effect; offsets ≥ 0x100 DECERR | C04, D42 |
| Reserved bits / offsets in 0x00–0xFF | read 0, writes ignored (0x1C, 0x3C, 0x5C, 0x8C, 0xBC, 0xDC, 0xF8, 0xFC) | D04, D07 |
| RO / WO / RW1C | C01; W1C race: set wins | C01, C02 |
| Debug access | read side-effect free; debug write unsupported | C05 |
| Reset values | as workbook; build-parameter fields read the parameter: `max_lanes` (MAX_LANES=4 → `11`), `max_outstanding` (MAX_OUTSTANDING=8), so DMA_ATTR reads 0x0008_0FF0 after reset (D34); dl_enable / forcerxmode of lanes not built read 0 (B0227/R75) | §4 |

## 2. Reset scope

| Control | Registers (config) | Status / counters / IRQ_STATUS | Timestamp | GSP FIFO | Ownership | PHY |
|---|---|---|---|---|---|---|
| `resetn` (power-on) | reset values | cleared | cleared | flushed | `00`/`00`; writes in flight drained (`reset_drain_pending`) | reset pulse (P04) |
| `CORE_CONFIG.full_reset` (WO) | reset values | cleared | cleared | flushed | `00`/`00`; writes in flight drained (`reset_drain_pending`) | reset pulse |
| `CORE_CONFIG.soft_reset` (RW level; 0→1 starts the sequence) | preserved | cleared, exact list in C10; events suppressed while 1, stale-epoch events never recorded | preserved | flushed | SW_OWNED sides kept; side in flight drained (`reset_drain_pending`, also after a short pulse) and rewound without event, epoch+1 (M13, M15) | not reset |
| `PHY_CONFIG.dphy_rst_req` (WO) | preserved | preserved | preserved | preserved | preserved | reset pulse |
| `core_enable` 1→0, `dma_enable` 1→0, `dma_abort` 0→1 ("disable") | preserved | events of the abort recorded normally | preserved | preserved | capture in flight aborted: drain, then finalised once per `err_frame_policy` (M16, M07) | not reset |

Ownership and IRQ for each case: transition table in spec_decisions §2.3.

`CORE_STATUS.reset_in_progress` = `soft_reset` OR PHY reset sequence (IP
1.2.0: MAS14 B1497, CSR14 RD!G41; migration V5.1, gap G15). The private
drains are no longer part of it:

- `reset_drain_pending` (M13) is latched at `soft_reset` 0→1, `full_reset`
  and `resetn`, and clears only when every write issued before the reset has
  its response and the side in flight is finalised without event; while it is
  set `DMA_STATUS.dma_busy` = 1 and no side is claimed.
- `disable_drain_pending` runs from a disable cause with a capture in flight
  until its finalisation is published (M16); `dma_busy` = 1 meanwhile.
- A `core_enable` 1→0 stop (C37) and a soft reset not yet applied by a
  byte-clock edge are internal.

Software that reads `reset_in_progress` = 0 **and** `DMA_STATUS.dma_busy` = 0
may reconfigure and reuse buffers: no old write can still land (the driver's
`fx1_csi2_soft_reset` waits for both). `full_reset` abandons the writes in
flight and is issued only while `dma_busy` = 0 (B1644; the driver refuses it
otherwise). Events are blocked by the Reset Gate (soft_reset, PHY reset sequence, then
RST_TAIL = 256 sys_clk cycles; V5.2, D64), not during a disable drain (C08). PHY calibration after the reset pulse (~340 µs,
PHY_ADAPTER_CONTRACT §3.2) is not covered: wait for stop-state.
`full_reset` scope over the register file follows the workbook text ("same
path as resetn"); open item in spec_decisions §4.

## 3. Dynamic fields and event sources

Status must come from the real source; no hard-coded "ready" values.

| Register.field | Source | Notes |
|---|---|---|
| PROTOCOL_CONFIG.active_lanes_applied | Lane Management, latched in ST_IDLE; level read-back of active_lanes_reg (B0379, B1500) | 0 until first adoption; back to 0 only when Lane Management itself resets (resetn, full_reset, or soft_reset applied on a byte-clock edge). A soft_reset issued with the byte clock stopped leaves it at the value in use (D53, D77) |
| PHY_STATUS.cl_stopstate | PHY `stopstateclk` via adapter | PHY_ADAPTER_CONTRACT |
| PHY_STATUS.cl_ulps | `!cl_ulpsactivenot` | **VP integration deviation (D74)**: the macro top leaves the clock lane UlpsActiveNot unconnected; the VP reads the internal net `nc_u_mipi_4_rx_dphy_ns_ulpsactivenotclk` read-only through `DphyRxWrapper::clk_ulps_active_not()` (no netlist change). Set from ULPS entry until Mark-1 (CSR14 RD!G54), taken only after the PHY start-up (in shutdown the core drives the net 0); X / Z read 0. `cl_ulps_line` stays set until Stop State (RD!G56). Silicon: OQ10 open |
| PHY_STATUS.cl_rxclkactivehs | PHY `rxclkactivehs` | |
| PHY_STATUS.cl_ulps_line (bit 3) | `!rxulpsclknot` of the PHY, 1 in ULPS (RD!G56, B1504) | reads 0 after reset and in shutdown |
| PHY_STATUS.init_done | adapter: FSM state 7 and lanes enabled (P05, P11) | never proof of calibration |
| LANE_STATUS.laneN_stopstate | PHY `stopstatedata_N` | |
| LANE_STATUS.laneN_sot_error / sot_sync_error | sticky from PHY `errsoths_N` / `errsotsynchs_N` of an enabled lane | cleared by soft_reset (C11) |
| LANE_STATUS.laneN_skewcalhs | PHY `rxskewcalhs` (single, common) | adapter contract: not per lane |
| CORE_STATUS.line_buffer_full, BUFFER_STATUS.linebuf_fill | Line Buffer, live level (C27) | |
| CORE_STATUS.active_src / src_switch_pending | TPG Mux, live (Switch Control FSM) | |
| BUFFER_STATUS.linebuf_overflow | sticky from a refused Line Buffer write | cleared by soft_reset |
| CORE_STATUS.dt_conflict | set while `metadata_capture_en` with `metadata_dt` 0x10/0x11/0x2B/0x2C; sticky until soft_reset (set again at once if still true) | D05 (migration) |
| CORE_STATUS.* (other), LANE_ALIGN_STATUS.* | Packet Analyzer, Lane Management | |
| VCn_IMAGE_INFO1/2, EMBEDDED_DATA_INFO_VCn, EMB_EXTRACT_VCn_VALm | Frame Context, published at FE of a non-orphan, non-dropped sensor frame | C28, C32 |
| FRAME_COUNT | Frame Context: +1 at every capture_end, dropped or not (RD!G87) | migration D02 |
| TIMESTAMP_LO/HI | Frame Context: the lead-FS timestamp (64.24 counter, TS_INCR per sys_clk) published at a capture_end that is not dropped, with frame_received (RD!G183) | migration D01 |
| ERROR_CAPTURE | Error Capture Unit (MAS14 Block 11, B1157-B1195): first error of the newest capture with an error; newest/previous tracked | migration V2 |
| BUFFER_STATUS.meta_overflow | sticky: an embedded payload word lost on the full metadata staging FIFO (B0939); also raises IRQ 13 | migration V2 |
| DMA_STATUS.active_buffer, FRAME_ID | DMA Frame Binder: the buffer most recently claimed; FRAME_ID half written at the claim | migration V3 |
| DMA_STATUS.dma_busy | any Buffer FSM in ST_WRITE, ST_DRAIN or ST_ABORT (B1385) | migration V3 |
| BUFFER_OWNERSHIP | Buffer FSM (Table 6-75); BUFFER_RELEASE pulses ST_SW_* → ST_FREE at the next sys_clk edge, ignored otherwise (B1411) | migration V3 |
| BUFFER_ERROR_INFO | live per buffer: 0xFFFF at the claim, smallest last OKAY line over the joined channels, stops at the first error (B1384) | migration V3 |
| AXI_FAULT_TRACE / AXI_FAULT_ADDR | the first SLVERR / DECERR response since the last soft reset; awid {stream, buffer} | migration V3 (G09) |
| AXI_ERROR_COUNT | every SLVERR / DECERR response, saturating | |
| BUFFER_STATUS.dma_overflow | sticky: a beat lost on a full RAW FIFO, a line longer than bytes_per_line, a write outside its region; also IRQ 13 on every event | migration V3 (G08) |
| ECC/CRC/FRAME_DROP/LANE_ABORT/AXI_ERROR counters | blocks 2, 3, 10, 13 | saturating at the field width (C09, CSR14) |
| PACKET_COUNT | Packet Analyzer, every long packet | wraps 0xFFFF_FFFF → 0 (RD!G85, migration D04) |
| IRQ_STATUS bits 0–8 | Packet Analyzer | |
| IRQ_STATUS bits 9, 10, 11 | PHY errsoths / errsotsynchs / stop-state entry of an enabled data lane | C14 |
| IRQ_STATUS bit 12 | rise of `linebuffer_full` while the sensor path is selected | |
| IRQ_STATUS bit 13 | rise of a Line Buffer overflow, receive FIFO overflow (C25), GSP FIFO overflow; DMA from M4 | |
| IRQ_STATUS bits 14, 15 | Control FSM `frame_drop_pulse` (capture_dropped or Frame Binder dma_drop = no free buffer, at capture_end), Frame Context `capture_done` | migration D02, D03 |
| IRQ_STATUS bits 16–18 | DMA (M4) | |
| IRQ_STATUS bit 19 | Lane Management abort | |
| IRQ_STATUS bits 20, 21, 22, 23 | Frame Context resolution check, Byte-to-Pixel `err_wc_align`, Format Bridge overflow, Frame Context frame-number check | C36 |

### Registers with read or write side effects

| Register | Access | Side effect |
|---|---|---|
| CORE_CONFIG.full_reset | WO | PHY + datapath + registers reset; reads 0 |
| CORE_CONFIG.soft_reset | RW level | datapath reset while 1 |
| PHY_CONFIG.dphy_rst_req | WO | PHY reset pulse (P04); reads 0 |
| IRQ_STATUS | RW1C | clear; set-wins race (C02) |
| GENERIC_SHORT_PACKET | RO | bus read pops head; debug read peeks (D12) |
| TIMESTAMP_LO | RO | bus read snapshots HI (C06) |
| METADATA_RECORD_ID | RW | sampled at capture open |
| EXPECTED_RESOLUTION | RW | sampled at each Frame Start of the channel; 0 reports every frame (C36) |
| STREAM_CONFIG.stream_format | RW | 0 = packed RAW10/RAW12, 1 = RAW16 (CSR14 RD!G34, reset 0); changed only while the path is disabled |
| STREAM_CONFIG.stream_follow_dma_drop | RW | stored (reset 0); the skip behaviour is V4.3 |
| META_AREA_SIZE | RW | stored; layout 2 × (DMA_BUFFER_SIZE + META_AREA_SIZE) per buffer is V3.1 |
| STREAM_CONFIG.axis_enable | RW | 1→0: the line in flight at the ISP is closed with an abort beat |
| TPG_CONTROL.tpg_enable | RW | also selects the source: the switch takes effect when neither source has a frame in flight (CORE_STATUS.src_switch_pending) |
| BUFFER_RELEASE | WO | SW_OWNED_* → HW_OWNED; no effect on HW_OWNED (M11) |
| DMA_CONTROL.dma_abort | RW level | 0→1: abort in-flight capture, drain, finalise per policy (M16); while 1: no claim, starting captures dropped (M10) |
| DMA_CONTROL.dma_enable, CORE_CONFIG.core_enable | RW | 1→0 with a capture in flight: same abort as `dma_abort` (M16); `DMA_STATUS.dma_busy` covers the drain (V5.1) |
| CORE_CONFIG.core_enable | RW | 1→0 latched (C37): open captures end as dropped, the drop sequence and the stream abort run even if the bit is set again at once; receive FIFO held flushed until the abort beat has been accepted (internal stop latch; `reset_in_progress` no longer shows it, V5.1) |
| TPG_CONTROL.* (except tpg_enable) | RW | effective at next TPG frame |
| PROTOCOL_CONFIG.active_lanes | RW | effective in Lane Management ST_IDLE |

## 4. Field inventory (generated)

`Row` is the Excel row of sheet "Register Definition". `param` = value of a
build parameter.

| Offset | Register | Reset | Field | Bits | Access | Field reset | Row |
|---|---|---|---|---|---|---|---|
| 0x00 | IP_VERSION | 0x00010200 | ip_version | [31:0] | RO | 0x10200 | 5 |
| 0x04 | CORE_CONFIG | 0x00000001 | core_enable | [0] | RW | 0x1 | 7 |
|  |  |  | soft_reset | [1] | RW | 0x0 | 8 |
|  |  |  | full_reset | [2] | WO | 0x0 | 9 |
|  |  |  | Reserved | [31:3] | RO | 0x0 | 10 |
| 0x08 | PROTOCOL_CONFIG | 0x00000003 | active_lanes | [1:0] | RW | 0x3 | 12 |
|  |  |  | Reserved | [7:2] | RO | 0x0 | 13 |
|  |  |  | max_lanes | [9:8] | RO | param | 14 |
|  |  |  | active_lanes_applied | [11:10] | RO | 0x0 | 15 |
|  |  |  | vc_exposure_map | [12] | RW | 0x0 | 16 |
|  |  |  | Reserved | [31:13] | RO | 0x0 | 17 |
| 0x0C | PHY_CONFIG | 0x00000078 | phy_enable | [0] | RW | 0x0 | 19 |
|  |  |  | dphy_rst_req | [1] | WO | 0x0 | 20 |
|  |  |  | cl_enable | [2] | RW | 0x0 | 21 |
|  |  |  | dl_enable | [6:3] | RW | 0xF | 22 |
|  |  |  | forcerxmode | [10:7] | RW | 0x0 | 23 |
|  |  |  | Reserved | [31:11] | RO | 0x0 | 24 |
| 0x10 | METADATA_DT_CONFIG | 0x00000012 | metadata_dt | [5:0] | RW | 0x12 | 26 |
|  |  |  | Reserved | [7:6] | RO | 0x0 | 27 |
|  |  |  | metadata_capture_en | [8] | RW | 0x0 | 28 |
|  |  |  | fnum_check_en | [9] | RW | 0x0 | 29 |
|  |  |  | emb_extract_en | [10] | RW | 0x0 | 30 |
|  |  |  | Reserved | [31:11] | RO | 0x0 | 31 |
| 0x14 | STREAM_CONFIG | 0x00000001 | axis_enable | [0] | RW | 0x1 | 33 |
|  |  |  | stream_format | [1] | RW | 0x0 | 34 |
|  |  |  | stream_follow_dma_drop | [2] | RW | 0x0 | 35 |
|  |  |  | Reserved | [31:3] | RO | 0x0 | 36 |
| 0x18 | EXPECTED_RESOLUTION | 0x00000000 | expected_width | [15:0] | RW | 0x0 | 38 |
|  |  |  | expected_height | [31:16] | RW | 0x0 | 39 |
| 0x20 | CORE_STATUS | 0x00000000 | reset_in_progress | [0] | RO | 0x0 | 41 |
|  |  |  | line_buffer_full | [1] | RO | 0x0 | 42 |
|  |  |  | sp_fifo_not_empty | [2] | RO | 0x0 | 43 |
|  |  |  | sp_fifo_full | [3] | RO | 0x0 | 44 |
|  |  |  | null_blank_seen | [4] | RO | 0x0 | 45 |
|  |  |  | active_src | [5] | RO | 0x0 | 46 |
|  |  |  | src_switch_pending | [6] | RO | 0x0 | 47 |
|  |  |  | dt_conflict | [7] | RO | 0x0 | 48 |
|  |  |  | Reserved | [11:8] | RO | 0x0 | 49 |
|  |  |  | vc_unsupported_seen | [12] | RO | 0x0 | 50 |
|  |  |  | Reserved | [31:13] | RO | 0x0 | 51 |
| 0x24 | PHY_STATUS | 0x00000000 | cl_stopstate | [0] | RO | 0x0 | 53 |
|  |  |  | cl_ulps | [1] | RO | 0x0 | 54 |
|  |  |  | cl_rxclkactivehs | [2] | RO | 0x0 | 55 |
|  |  |  | cl_ulps_line | [3] | RO | 0x0 | 56 |
|  |  |  | init_done | [4] | RO | 0x0 | 57 |
|  |  |  | Reserved | [31:5] | RO | 0x0 | 58 |
| 0x28 | LANE_STATUS | 0x00000000 | lane0_stopstate | [0] | RO | 0x0 | 60 |
|  |  |  | lane0_sot_error | [1] | RO | 0x0 | 61 |
|  |  |  | lane0_sot_sync_error | [2] | RO | 0x0 | 62 |
|  |  |  | lane0_skewcalhs | [3] | RO | 0x0 | 63 |
|  |  |  | Reserved | [4] | RO | 0x0 | 64 |
|  |  |  | Reserved | [7:5] | RO | 0x0 | 65 |
|  |  |  | lane1_stopstate | [8] | RO | 0x0 | 66 |
|  |  |  | lane1_sot_error | [9] | RO | 0x0 | 67 |
|  |  |  | lane1_sot_sync_error | [10] | RO | 0x0 | 68 |
|  |  |  | lane1_skewcalhs | [11] | RO | 0x0 | 69 |
|  |  |  | Reserved | [12] | RO | 0x0 | 70 |
|  |  |  | Reserved | [15:13] | RO | 0x0 | 71 |
|  |  |  | lane2_stopstate | [16] | RO | 0x0 | 72 |
|  |  |  | lane2_sot_error | [17] | RO | 0x0 | 73 |
|  |  |  | lane2_sot_sync_error | [18] | RO | 0x0 | 74 |
|  |  |  | lane2_skewcalhs | [19] | RO | 0x0 | 75 |
|  |  |  | Reserved | [20] | RO | 0x0 | 76 |
|  |  |  | Reserved | [23:21] | RO | 0x0 | 77 |
|  |  |  | lane3_stopstate | [24] | RO | 0x0 | 78 |
|  |  |  | lane3_sot_error | [25] | RO | 0x0 | 79 |
|  |  |  | lane3_sot_sync_error | [26] | RO | 0x0 | 80 |
|  |  |  | lane3_skewcalhs | [27] | RO | 0x0 | 81 |
|  |  |  | Reserved | [28] | RO | 0x0 | 82 |
|  |  |  | Reserved | [31:29] | RO | 0x0 | 83 |
| 0x2C | PACKET_COUNT | 0x00000000 | packet_count | [31:0] | RO | 0x0 | 85 |
| 0x30 | FRAME_COUNT | 0x00000000 | frame_count | [31:0] | RO | 0x0 | 87 |
| 0x34 | BUFFER_STATUS | 0x00000000 | linebuf_fill | [15:0] | RO | 0x0 | 89 |
|  |  |  | linebuf_overflow | [16] | RO | 0x0 | 90 |
|  |  |  | sp_fifo_overflow | [17] | RO | 0x0 | 91 |
|  |  |  | meta_overflow | [18] | RO | 0x0 | 92 |
|  |  |  | dma_overflow | [19] | RO | 0x0 | 93 |
|  |  |  | Reserved | [31:20] | RO | 0x0 | 94 |
| 0x38 | LANE_ALIGN_STATUS | 0x00000000 | lm_fsm_state | [2:0] | RO | 0x0 | 96 |
|  |  |  | abort_sync_err | [3] | RO | 0x0 | 97 |
|  |  |  | abort_fifo_full | [4] | RO | 0x0 | 98 |
|  |  |  | abort_unarmed | [5] | RO | 0x0 | 99 |
|  |  |  | deskew_burst_seen | [6] | RO | 0x0 | 100 |
|  |  |  | Reserved | [7] | RO | 0x0 | 101 |
|  |  |  | abort_lane_sync_seen | [11:8] | RO | 0x0 | 102 |
|  |  |  | Reserved | [31:12] | RO | 0x0 | 103 |
| 0x40 | GLOBAL_IRQ_ENABLE | 0x00000000 | global_enable | [0] | RW | 0x0 | 105 |
|  |  |  | Reserved | [31:1] | RO | 0x0 | 106 |
| 0x44 | IRQ_STATUS | 0x00000000 | frame_level_err_vc0 | [0] | RW1C | 0x0 | 108 |
|  |  |  | frame_sync_err_vc0 | [1] | RW1C | 0x0 | 109 |
|  |  |  | frame_level_err_vc1 | [2] | RW1C | 0x0 | 110 |
|  |  |  | frame_sync_err_vc1 | [3] | RW1C | 0x0 | 111 |
|  |  |  | crc_error | [4] | RW1C | 0x0 | 112 |
|  |  |  | ecc_1bit_error | [5] | RW1C | 0x0 | 113 |
|  |  |  | ecc_2bit_error | [6] | RW1C | 0x0 | 114 |
|  |  |  | unsupported_dt | [7] | RW1C | 0x0 | 115 |
|  |  |  | wc_corruption | [8] | RW1C | 0x0 | 116 |
|  |  |  | sot_error | [9] | RW1C | 0x0 | 117 |
|  |  |  | sot_sync_error | [10] | RW1C | 0x0 | 118 |
|  |  |  | stop_state | [11] | RW1C | 0x0 | 119 |
|  |  |  | line_buffer_full | [12] | RW1C | 0x0 | 120 |
|  |  |  | buffer_overflow | [13] | RW1C | 0x0 | 121 |
|  |  |  | frame_dropped | [14] | RW1C | 0x0 | 122 |
|  |  |  | frame_received | [15] | RW1C | 0x0 | 123 |
|  |  |  | buf_done_ok | [16] | RW1C | 0x0 | 124 |
|  |  |  | buf_done_err | [17] | RW1C | 0x0 | 125 |
|  |  |  | axi_write_error | [18] | RW1C | 0x0 | 126 |
|  |  |  | lane_align_abort | [19] | RW1C | 0x0 | 127 |
|  |  |  | resolution_mismatch | [20] | RW1C | 0x0 | 128 |
|  |  |  | err_wc_align | [21] | RW1C | 0x0 | 129 |
|  |  |  | fmtbridge_overflow | [22] | RW1C | 0x0 | 130 |
|  |  |  | frame_num_seq_err | [23] | RW1C | 0x0 | 131 |
|  |  |  | Reserved | [31:24] | RO | 0x0 | 132 |
| 0x48 | IRQ_ENABLE | 0x00000000 | irq_enable_mask | [23:0] | RW | 0x0 | 134 |
|  |  |  | Reserved | [31:24] | RO | 0x0 | 135 |
| 0x4C | ECC_ERROR_COUNT | 0x00000000 | ecc_1bit_count | [15:0] | RO | 0x0 | 137 |
|  |  |  | ecc_2bit_count | [31:16] | RO | 0x0 | 138 |
| 0x50 | CRC_ERROR_COUNT | 0x00000000 | crc_error_count | [31:0] | RO | 0x0 | 140 |
| 0x54 | FRAME_DROP_COUNT | 0x00000000 | frame_drop_count | [31:0] | RO | 0x0 | 142 |
| 0x58 | LANE_ABORT_COUNT | 0x00000000 | lane_abort_count | [15:0] | RO | 0x0 | 144 |
|  |  |  | Reserved | [31:16] | RO | 0x0 | 145 |
| 0x60 | VC0_IMAGE_INFO1 | 0x00000000 | byte_count | [15:0] | RO | 0x0 | 147 |
|  |  |  | line_count | [31:16] | RO | 0x0 | 148 |
| 0x64 | VC0_IMAGE_INFO2 | 0x00000000 | data_type | [5:0] | RO | 0x0 | 150 |
|  |  |  | width_mismatch | [6] | RO | 0x0 | 151 |
|  |  |  | height_mismatch | [7] | RO | 0x0 | 152 |
|  |  |  | Reserved | [31:8] | RO | 0x0 | 153 |
| 0x68 | VC1_IMAGE_INFO1 | 0x00000000 | byte_count | [15:0] | RO | 0x0 | 155 |
|  |  |  | line_count | [31:16] | RO | 0x0 | 156 |
| 0x6C | VC1_IMAGE_INFO2 | 0x00000000 | data_type | [5:0] | RO | 0x0 | 158 |
|  |  |  | width_mismatch | [6] | RO | 0x0 | 159 |
|  |  |  | height_mismatch | [7] | RO | 0x0 | 160 |
|  |  |  | Reserved | [31:8] | RO | 0x0 | 161 |
| 0x70 | GENERIC_SHORT_PACKET | 0x00000000 | data_type | [5:0] | RO | 0x0 | 163 |
|  |  |  | virtual_channel | [7:6] | RO | 0x0 | 164 |
|  |  |  | data | [23:8] | RO | 0x0 | 165 |
|  |  |  | Reserved | [31:24] | RO | 0x0 | 166 |
| 0x74 | EMBEDDED_DATA_INFO_VC0 | 0x00000000 | embedded_word_count_vc0 | [15:0] | RO | 0x0 | 168 |
|  |  |  | embedded_line_count_vc0 | [23:16] | RO | 0x0 | 169 |
|  |  |  | Reserved | [31:24] | RO | 0x0 | 170 |
| 0x78 | EMBEDDED_DATA_INFO_VC1 | 0x00000000 | embedded_word_count_vc1 | [15:0] | RO | 0x0 | 172 |
|  |  |  | embedded_line_count_vc1 | [23:16] | RO | 0x0 | 173 |
|  |  |  | Reserved | [31:24] | RO | 0x0 | 174 |
| 0x7C | METADATA_RECORD_ID | 0x00000000 | metadata_record_id | [31:0] | RW | 0x0 | 176 |
| 0x80 | FRAME_ID | 0x00000000 | frame_id_buf0 | [13:0] | RO | 0x0 | 178 |
|  |  |  | Reserved | [15:14] | RO | 0x0 | 179 |
|  |  |  | frame_id_buf1 | [29:16] | RO | 0x0 | 180 |
|  |  |  | Reserved | [31:30] | RO | 0x0 | 181 |
| 0x84 | TIMESTAMP_LO | 0x00000000 | timestamp_lo | [31:0] | RO | 0x0 | 183 |
| 0x88 | TIMESTAMP_HI | 0x00000000 | timestamp_hi | [31:0] | RO | 0x0 | 185 |
| 0x90 | DMA_CONTROL | 0x00000010 | dma_enable | [0] | RW | 0x0 | 187 |
|  |  |  | dma_start | [1] | RW | 0x0 | 188 |
|  |  |  | dma_abort | [2] | RW | 0x0 | 189 |
|  |  |  | dma_format | [3] | RW | 0x0 | 190 |
|  |  |  | err_frame_policy | [4] | RW | 0x1 | 191 |
|  |  |  | Reserved | [31:5] | RO | 0x0 | 192 |
| 0x94 | DMA_BUFFER0_ADDR | 0x00000000 | dma_buffer0_addr | [31:0] | RW | 0x0 | 194 |
| 0x98 | DMA_BUFFER1_ADDR | 0x00000000 | dma_buffer1_addr | [31:0] | RW | 0x0 | 196 |
| 0x9C | DMA_BUFFER_SIZE | 0x00000000 | dma_buffer_size | [31:0] | RW | 0x0 | 198 |
| 0xA0 | DMA_ATTR | 0x00000FF0 | awqos | [3:0] | RW | 0x0 | 200 |
|  |  |  | max_burst_len | [11:4] | RW | 0xFF | 201 |
|  |  |  | awprot | [14:12] | RW | 0x0 | 202 |
|  |  |  | Reserved | [15] | RO | 0x0 | 203 |
|  |  |  | max_outstanding | [22:16] | RO | param | 204 |
|  |  |  | Reserved | [31:23] | RO | 0x0 | 205 |
| 0xA4 | DMA_STATUS | 0x00000000 | dma_busy | [0] | RO | 0x0 | 207 |
|  |  |  | active_buffer | [1] | RO | 0x0 | 208 |
|  |  |  | Reserved | [31:2] | RO | 0x0 | 209 |
| 0xA8 | LINE_PITCH | 0x00000000 | bytes_per_line | [15:0] | RW | 0x0 | 211 |
|  |  |  | line_padding | [23:16] | RW | 0x0 | 212 |
|  |  |  | Reserved | [31:24] | RO | 0x0 | 213 |
| 0xAC | BUFFER_OWNERSHIP | 0x00000000 | buf0_state | [1:0] | RO | 0x0 | 215 |
|  |  |  | buf1_state | [3:2] | RO | 0x0 | 216 |
|  |  |  | Reserved | [31:4] | RO | 0x0 | 217 |
| 0xB0 | BUFFER_RELEASE | 0x00000000 | release_buf0 | [0] | WO | 0x0 | 219 |
|  |  |  | release_buf1 | [1] | WO | 0x0 | 220 |
|  |  |  | Reserved | [31:2] | RO | 0x0 | 221 |
| 0xB4 | BUFFER_ERROR_INFO | 0x00000000 | buf0_last_valid_line | [15:0] | RO | 0x0 | 223 |
|  |  |  | buf1_last_valid_line | [31:16] | RO | 0x0 | 224 |
| 0xB8 | META_AREA_SIZE | 0x00000000 | meta_area_size | [31:0] | RW | 0x0 | 226 |
| 0xC0 | TPG_CONTROL | 0x00000000 | tpg_enable | [0] | RW | 0x0 | 228 |
|  |  |  | tpg_pattern | [1] | RW | 0x0 | 229 |
|  |  |  | tpg_dual_vc_en | [2] | RW | 0x0 | 230 |
|  |  |  | tpg_pixel_format | [3] | RW | 0x0 | 231 |
|  |  |  | tpg_cfa_order | [5:4] | RW | 0x0 | 232 |
|  |  |  | Reserved | [31:6] | RO | 0x0 | 233 |
| 0xC4 | ERROR_CAPTURE | 0x00000000 | fault_line_number | [15:0] | RO | 0x0 | 235 |
|  |  |  | fault_frame_id | [29:16] | RO | 0x0 | 236 |
|  |  |  | fault_vc | [31:30] | RO | 0x0 | 237 |
| 0xC8 | AXI_FAULT_TRACE | 0x00000000 | awid | [7:0] | RO | 0x0 | 239 |
|  |  |  | resp | [9:8] | RO | 0x0 | 240 |
|  |  |  | Reserved | [31:10] | RO | 0x0 | 241 |
| 0xCC | AXI_FAULT_ADDR | 0x00000000 | fault_awaddr | [31:0] | RO | 0x0 | 243 |
| 0xD0 | AXI_ERROR_COUNT | 0x00000000 | bresp_slverr_count | [15:0] | RO | 0x0 | 245 |
|  |  |  | bresp_decerr_count | [31:16] | RO | 0x0 | 246 |
| 0xD4 | TPG_RESOLUTION | 0x00000000 | tpg_width | [15:0] | RW | 0x0 | 248 |
|  |  |  | tpg_height | [31:16] | RW | 0x0 | 249 |
| 0xD8 | TPG_BLANKING | 0x00000000 | tpg_hblank | [15:0] | RW | 0x0 | 251 |
|  |  |  | tpg_vblank | [31:16] | RW | 0x0 | 252 |
| 0xE0 | EMB_EXTRACT_CFG0 | 0x00000000 | len | [2:0] | RW | 0x0 | 254 |
|  |  |  | Reserved | [7:3] | RO | 0x0 | 255 |
|  |  |  | byte_offset | [23:8] | RW | 0x0 | 256 |
|  |  |  | line_idx | [31:24] | RW | 0x0 | 257 |
| 0xE4 | EMB_EXTRACT_CFG1 | 0x00000000 | len | [2:0] | RW | 0x0 | 259 |
|  |  |  | Reserved | [7:3] | RO | 0x0 | 260 |
|  |  |  | byte_offset | [23:8] | RW | 0x0 | 261 |
|  |  |  | line_idx | [31:24] | RW | 0x0 | 262 |
| 0xE8 | EMB_EXTRACT_VC0_VAL0 | 0x00000000 | value | [31:0] | RO | 0x0 | 264 |
| 0xEC | EMB_EXTRACT_VC0_VAL1 | 0x00000000 | value | [31:0] | RO | 0x0 | 266 |
| 0xF0 | EMB_EXTRACT_VC1_VAL0 | 0x00000000 | value | [31:0] | RO | 0x0 | 268 |
| 0xF4 | EMB_EXTRACT_VC1_VAL1 | 0x00000000 | value | [31:0] | RO | 0x0 | 270 |

