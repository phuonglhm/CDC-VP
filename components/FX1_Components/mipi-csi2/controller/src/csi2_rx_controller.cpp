#include "fx1_csi2/csi2_rx_controller.h"

#include <cstring>

// Field masks, access masks and reset values come from the generated register
// map (tools/csr_workbook.py, CSR14 workbook). The CSR contract test checks
// them against a table produced by the independent parser tools/csr_oracle.py
// (V1.1), so using the generated masks here keeps the check independent.
#define FM(reg, field) FX1_CSI2_##reg##_##field##_MASK
#define RWM(reg) FX1_CSI2_##reg##_RW_MASK

namespace fx1::csi2 {

namespace {
bool is1(const sc_dt::sc_logic& v) { return v == sc_dt::SC_LOGIC_1; }

constexpr uint32_t kIrqBits = (1u << IRQ_COUNT) - 1;
static_assert(FX1_CSI2_IRQ_STATUS_RW1C_MASK == kIrqBits, "IRQ_STATUS width");
static_assert(FX1_CSI2_IP_VERSION_EXPECTED == 0x00010200u, "IP 1.2.0 register map");

// RO bits a datapath block may write through hw_set_ro, per register word.
uint32_t hw_owned_mask(uint32_t off) {
    switch (off) {
    case FX1_CSI2_PROTOCOL_CONFIG: return FM(PROTOCOL_CONFIG, ACTIVE_LANES_APPLIED);
    // Live levels of the sys_clk domain (line_buffer_full, active_src,
    // src_switch_pending, linebuf_fill) are read from the datapath, not stored.
    case FX1_CSI2_CORE_STATUS: return FM(CORE_STATUS, NULL_BLANK_SEEN) | FM(CORE_STATUS, VC_UNSUPPORTED_SEEN);
    case FX1_CSI2_BUFFER_STATUS: return FM(BUFFER_STATUS, LINEBUF_OVERFLOW) | FM(BUFFER_STATUS, META_OVERFLOW);
    case FX1_CSI2_LANE_ALIGN_STATUS:
        return FM(LANE_ALIGN_STATUS, LM_FSM_STATE) | FM(LANE_ALIGN_STATUS, ABORT_SYNC_ERR) |
               FM(LANE_ALIGN_STATUS, ABORT_FIFO_FULL) | FM(LANE_ALIGN_STATUS, ABORT_UNARMED) |
               FM(LANE_ALIGN_STATUS, DESKEW_BURST_SEEN) | FM(LANE_ALIGN_STATUS, ABORT_LANE_SYNC_SEEN);
    case FX1_CSI2_VC0_IMAGE_INFO1: case FX1_CSI2_VC1_IMAGE_INFO1:
        return FM(VC0_IMAGE_INFO1, BYTE_COUNT) | FM(VC0_IMAGE_INFO1, LINE_COUNT);
    case FX1_CSI2_VC0_IMAGE_INFO2: case FX1_CSI2_VC1_IMAGE_INFO2:
        return FM(VC0_IMAGE_INFO2, DATA_TYPE) | FM(VC0_IMAGE_INFO2, WIDTH_MISMATCH) | FM(VC0_IMAGE_INFO2, HEIGHT_MISMATCH);
    case FX1_CSI2_EMBEDDED_DATA_INFO_VC0:
        return FM(EMBEDDED_DATA_INFO_VC0, EMBEDDED_WORD_COUNT_VC0) | FM(EMBEDDED_DATA_INFO_VC0, EMBEDDED_LINE_COUNT_VC0);
    case FX1_CSI2_EMBEDDED_DATA_INFO_VC1:
        return FM(EMBEDDED_DATA_INFO_VC1, EMBEDDED_WORD_COUNT_VC1) | FM(EMBEDDED_DATA_INFO_VC1, EMBEDDED_LINE_COUNT_VC1);
    case FX1_CSI2_DMA_STATUS: return FM(DMA_STATUS, ACTIVE_BUFFER);
    case FX1_CSI2_BUFFER_ERROR_INFO:
        return FM(BUFFER_ERROR_INFO, BUF0_LAST_VALID_LINE) | FM(BUFFER_ERROR_INFO, BUF1_LAST_VALID_LINE);
    case FX1_CSI2_ERROR_CAPTURE:
        return FM(ERROR_CAPTURE, FAULT_LINE_NUMBER) | FM(ERROR_CAPTURE, FAULT_FRAME_ID) | FM(ERROR_CAPTURE, FAULT_VC);
    case FX1_CSI2_AXI_FAULT_TRACE: return FM(AXI_FAULT_TRACE, AWID) | FM(AXI_FAULT_TRACE, RESP);
    case FX1_CSI2_AXI_FAULT_ADDR:
    case FX1_CSI2_EMB_EXTRACT_VC0_VAL0: case FX1_CSI2_EMB_EXTRACT_VC0_VAL1:
    case FX1_CSI2_EMB_EXTRACT_VC1_VAL0: case FX1_CSI2_EMB_EXTRACT_VC1_VAL1:
        return 0xFFFFFFFFu;
    default: return 0;
    }
}

bool byte_enabled(const tlm::tlm_generic_payload& tx, unsigned i) {
    const unsigned char* be = tx.get_byte_enable_ptr();
    const unsigned n = tx.get_byte_enable_length();
    return be == nullptr || be[i % n] == TLM_BYTE_ENABLED;
}

uint32_t sat_add(uint32_t a, uint32_t n, uint32_t max) { return (max - a < n) ? max : a + n; }

// One MAX_OUTSTANDING parameter (B0227/R63): the number of AXI Engine lanes
// and the DMA engine's in-flight bound are the same value (V8, D62).
Csi2ControllerConfig normalized(Csi2ControllerConfig c) {
    c.sys.dma.max_outstanding = c.max_outstanding;
    return c;
}
}  // namespace

Csi2RxController::Csi2RxController(sc_core::sc_module_name nm, DphyRxWrapper& phy, Csi2ControllerConfig cfg)
    : sc_core::sc_module(nm),
      w_(phy),
      cfg_(normalized(std::move(cfg))),
      adapter_("phy_adapter", phy, cfg_.phy),
      lm_(cfg_.max_lanes),
      sys_(cfg_.sys) {
    if (cfg_.max_lanes != 1 && cfg_.max_lanes != 2 && cfg_.max_lanes != 4)
        SC_REPORT_FATAL("fx1/csi2/ctrl", "MAX_LANES must be 1, 2 or 4");
    if (cfg_.sensor_exposures != 1 && cfg_.sensor_exposures != 2)
        SC_REPORT_FATAL("fx1/csi2/ctrl", "SENSOR_EXPOSURES must be 1 or 2 (migration Q2)");
    {
        if (!ts_incr_matches(cfg_.sys_clk_period, cfg_.ts_incr))
            SC_REPORT_FATAL("fx1/csi2/ctrl", "TS_INCR does not match sys_clk_period (2^24 x ns per cycle)");
    }
    csr_socket.register_b_transport(this, &Csi2RxController::b_transport);
    csr_socket.register_transport_dbg(this, &Csi2RxController::transport_dbg);
    if (cfg_.sys_clk_period <= sc_core::SC_ZERO_TIME || cfg_.mm_clk_period <= sc_core::SC_ZERO_TIME)
        SC_REPORT_FATAL("fx1/csi2/ctrl", "sys_clk and mm_aclk periods must be positive");
    sys_.set_pa_events(&glue_);
    sys_.set_sys_events(&sys_glue_);
    sys_.dma().set_events(&dma_glue_);
    reset_registers();
    SC_METHOD(irq_method);
    sensitive << irq_ev_;
    SC_METHOD(resetn_method);
    sensitive << resetn;
    SC_METHOD(byteclk_monitor);
    sensitive << w_.rxbyteclkhs.posedge_event();
    dont_initialize();
    SC_METHOD(stopstate_monitor);
    sensitive << w_.stopstateclk;
    dont_initialize();
    SC_METHOD(phy_status_method);
    sensitive << adapter_.status_event();
    dont_initialize();
    sys_.set_evt_block([this] { return suppressed(); });  // Reset Gate over the ERROR_CAPTURE triggers (B1137)
    SC_THREAD(sys_thread);
    // AXI Engine (B1387): MAX_OUTSTANDING writes may be in flight; each lane
    // issues one AW at a time, the W channel is shared and kept in AW order.
    if (cfg_.max_outstanding == 0 || cfg_.max_outstanding > 127)
        SC_REPORT_FATAL("fx1/csi2/ctrl", "MAX_OUTSTANDING must be 1..127 (DMA_ATTR.max_outstanding is 7 bits)");
    for (unsigned i = 0; i < cfg_.max_outstanding; ++i)
        sc_core::sc_spawn(sc_bind(&Csi2RxController::dma_thread, this), sc_core::sc_gen_unique_name("axi_lane"));
}

// ---------------------------------------------------------------- reset

void Csi2RxController::reset_registers() {
    core_config_ = FX1_CSI2_CORE_CONFIG_RESET;
    protocol_config_ = FX1_CSI2_PROTOCOL_CONFIG_RESET;
    phy_config_ = FX1_CSI2_PHY_CONFIG_RESET & phy_rw_mask();  // lanes not built read 0 (B0227/R75)
    metadata_dt_config_ = FX1_CSI2_METADATA_DT_CONFIG_RESET;
    stream_config_ = FX1_CSI2_STREAM_CONFIG_RESET;
    expected_resolution_ = FX1_CSI2_EXPECTED_RESOLUTION_RESET;
    global_irq_enable_ = FX1_CSI2_GLOBAL_IRQ_ENABLE_RESET;
    irq_enable_ = FX1_CSI2_IRQ_ENABLE_RESET;
    metadata_record_id_ = FX1_CSI2_METADATA_RECORD_ID_RESET;
    dma_control_ = FX1_CSI2_DMA_CONTROL_RESET;
    dma_buf0_ = FX1_CSI2_DMA_BUFFER0_ADDR_RESET;
    dma_buf1_ = FX1_CSI2_DMA_BUFFER1_ADDR_RESET;
    dma_size_ = FX1_CSI2_DMA_BUFFER_SIZE_RESET;
    dma_attr_ = FX1_CSI2_DMA_ATTR_RESET;  // RW bits; max_outstanding is the parameter, merged on read
    line_pitch_ = FX1_CSI2_LINE_PITCH_RESET;
    meta_area_size_ = FX1_CSI2_META_AREA_SIZE_RESET;
    tpg_control_ = FX1_CSI2_TPG_CONTROL_RESET;
    tpg_resolution_ = FX1_CSI2_TPG_RESOLUTION_RESET;
    tpg_blanking_ = FX1_CSI2_TPG_BLANKING_RESET;
    emb_cfg0_ = FX1_CSI2_EMB_EXTRACT_CFG0_RESET;
    emb_cfg1_ = FX1_CSI2_EMB_EXTRACT_CFG1_RESET;
    dt_conflict_ = false;
    ro_.fill(0);
    irq_status_ = 0;
    irq_set_valid_.fill(false);
    cnt_ = Counters{};
    gsp_.clear();
    ts_lo_ = ts_hi_ = ts_hi_shadow_ = 0;
    buf_ = {BufState::HwOwned, BufState::HwOwned};
    lane_sot_err_ = lane_sot_sync_err_ = 0;
    axi_fault_latched_ = false;  // first fault since the last soft reset
    update_sys_config();
}

// soft_reset scope (C10): datapath status, counters, IRQ_STATUS, FIFO and
// latched capture context are cleared; configuration, the timestamp counter,
// ownership of the ping-pong sides (M15) with their FRAME_ID and
// BUFFER_ERROR_INFO, and the PHY-derived live fields are kept.
void Csi2RxController::clear_datapath_status() {
    const uint32_t keep_frame_id = ro_[FX1_CSI2_FRAME_ID / 4];
    const uint32_t keep_err_info = ro_[FX1_CSI2_BUFFER_ERROR_INFO / 4];
    const uint32_t keep_dma_status = ro_[FX1_CSI2_DMA_STATUS / 4];
    // LANE_ALIGN_STATUS is held by Lane Management (rxbyteclkhs): it is cleared
    // when Lane Management applies the reset on a byte-clock edge, not here, so
    // it survives a soft_reset issued while the byte clock is stopped (D53).
    const uint32_t keep_lane_align = ro_[FX1_CSI2_LANE_ALIGN_STATUS / 4];
    // PROTOCOL_CONFIG.active_lanes_applied is the level read-back of Lane
    // Management's active_lanes_reg through the Status Synchronizer (B0379,
    // B1500): it shows the value in use, which only Lane Management's own reset
    // (on a byte-clock edge, byteclk_monitor) returns to 0. Clearing it here
    // made a soft_reset issued without byte clock read 0 while Lane Management
    // kept its lane count (found by bring-up step 13, M99-050).
    const uint32_t keep_applied = ro_[FX1_CSI2_PROTOCOL_CONFIG / 4] & FM(PROTOCOL_CONFIG, ACTIVE_LANES_APPLIED);
    ro_.fill(0);
    ro_[FX1_CSI2_FRAME_ID / 4] = keep_frame_id;
    ro_[FX1_CSI2_BUFFER_ERROR_INFO / 4] = keep_err_info;
    ro_[FX1_CSI2_DMA_STATUS / 4] = keep_dma_status;
    ro_[FX1_CSI2_LANE_ALIGN_STATUS / 4] = keep_lane_align;
    ro_[FX1_CSI2_PROTOCOL_CONFIG / 4] = keep_applied;
    irq_status_ = 0;
    irq_set_valid_.fill(false);
    cnt_ = Counters{};
    gsp_.clear();
    ts_lo_ = ts_hi_ = ts_hi_shadow_ = 0;
    lane_sot_err_ = lane_sot_sync_err_ = 0;
    axi_fault_latched_ = false;  // first fault since the last soft reset
    dt_conflict_ = false;  // CORE_STATUS.dt_conflict: cleared by soft_reset (D05)
    update_dt_conflict();  // and set again at once while the condition holds
}

// D17 (RD!G16, RD!G230, B1275, B1594): software writes vc_exposure_map = 0
// before enabling the Test Pattern Generator; the model keeps the literal TID
// map and warns once per occurrence when the two are set together.
void Csi2RxController::warn_map_under_tpg() {
    const bool both = (protocol_config_ & FM(PROTOCOL_CONFIG, VC_EXPOSURE_MAP)) &&
                      (tpg_control_ & FM(TPG_CONTROL, TPG_ENABLE));
    if (both && !map_tpg_warned_)
        SC_REPORT_WARNING("fx1/csi2/ctrl", "PROTOCOL_CONFIG.vc_exposure_map = 1 with the Test Pattern Generator enabled "
                                           "(MAS14 B1594: write 0 first); TID follows the map (D17)");
    map_tpg_warned_ = both;
}

void Csi2RxController::observe_reset() {
    sys_.set_epoch(epoch_);
    if (obs_) obs_->source_reset(epoch_);  // VP observer: TVALID dropped without TLAST
}

void Csi2RxController::start_reset(bool full) {
    ++epoch_;
    sys_.reset(full);  // sys_clk domain (the frame_id counter survives soft_reset)
    observe_reset();
    sys_wake_ev_.notify(sc_core::SC_ZERO_TIME);
    if (full) {
        lm_.reset();  // asynchronous reset path, no byte clock needed
        bc_reset_pending_ = false;
        reset_registers();
        ts_base_ = sc_core::sc_time_stamp();
        apply_phy_config();       // phy_enable = 0 after the register reset
        request_phy_reset();
    } else {
        clear_datapath_status();
        // soft_reset is synchronised into rxbyteclkhs (CSR14 RD!G8, MAS14 B0246,
        // D53): with the byte clock running Lane Management applies it on the
        // next edge; with the clock stopped it has no effect there and Lane
        // Management keeps its state and status (C20 deferral removed).
        bc_reset_pending_ = is1(w_.rxclkactivehs.read());
    }
    disable_drain_pending_ = false;  // a reset supersedes a pending abort
    if (capture_in_flight_ || reset_drain_pending_) {  // a new reset keeps an unfinished drain
        reset_drain_pending_ = true;
        drain_req_ev_.notify(sc_core::SC_ZERO_TIME);
    }
    update_irq();
}

void Csi2RxController::disable_cause() {
    if (capture_in_flight_ && !disable_drain_pending_ && !reset_drain_pending_) {
        disable_drain_pending_ = true;
        drain_req_ev_.notify(sc_core::SC_ZERO_TIME);
    }
}

void Csi2RxController::hw_drain_complete() {
    reset_drain_pending_ = false;
    disable_drain_pending_ = false;
}

// PHY_CONFIG RW bits: dl_enable / forcerxmode of lanes not built are tied to 0 (B0227/R75).
uint32_t Csi2RxController::phy_rw_mask() const {
    const uint32_t built = (1u << cfg_.max_lanes) - 1;
    return (RWM(PHY_CONFIG) & ~(FM(PHY_CONFIG, DL_ENABLE) | FM(PHY_CONFIG, FORCERXMODE))) |
           (built << FX1_CSI2_PHY_CONFIG_DL_ENABLE_SHIFT) | (built << FX1_CSI2_PHY_CONFIG_FORCERXMODE_SHIFT);
}

// CORE_STATUS.dt_conflict (RD!G48, B0403/R29, D05): set while metadata_capture_en
// is set with a reserved data type, sticky until soft_reset.
void Csi2RxController::update_dt_conflict() {
    const uint32_t dt = metadata_dt_config_ & FM(METADATA_DT_CONFIG, METADATA_DT);
    if ((metadata_dt_config_ & FM(METADATA_DT_CONFIG, METADATA_CAPTURE_EN)) &&
        (dt == 0x10 || dt == 0x11 || dt == 0x2B || dt == 0x2C))
        dt_conflict_ = true;
}

// CORE_STATUS.reset_in_progress = seq_busy || CORE_CONFIG.soft_reset (MAS14
// B1497, CSR14 RD!G41; V5.1, D51, gap G15). The private drains (AXI writes
// already issued, still reported by DMA_STATUS.dma_busy), the pending byte-
// clock application of a soft reset and the core_enable 1 -> 0 stop latch are
// internal and no longer part of the public bit.
bool Csi2RxController::reset_in_progress() const {
    return (core_config_ & FM(CORE_CONFIG, SOFT_RESET)) || adapter_.reset_pulse_active();
}

// Reset Gate (MAS14 B1136): evt_block = gate_src || tail_cnt != 0, gate_src =
// soft_reset || phy_rst_in_progress (resetn held: the register file is in reset).
bool Csi2RxController::gate_src() const {
    return in_reset_ || (core_config_ & FM(CORE_CONFIG, SOFT_RESET)) || adapter_.reset_pulse_active();
}

bool Csi2RxController::suppressed() const { return gate_src() || sc_core::sc_time_stamp() < tail_end_; }

// A PHY reset sequence (phy_rst_in_progress) from any trigger: resetn, its
// release, dphy_rst_req, full_reset.
void Csi2RxController::request_phy_reset() {
    phy_seq_pending_ = true;
    adapter_.request_reset();
}

// End of a PHY reset sequence: tail_cnt <= RST_TAIL once gate_src falls. The
// adapter's status event also marks a completed or timed-out startup, which is
// not a reset and does not restart the tail.
void Csi2RxController::phy_status_method() {
    if (!phy_seq_pending_ || adapter_.reset_pulse_active()) return;
    phy_seq_pending_ = false;
    if (!(core_config_ & FM(CORE_CONFIG, SOFT_RESET)))
        tail_end_ = sc_core::sc_time_stamp() + cfg_.sys_clk_period * cfg_.rst_tail_cycles;
}

void Csi2RxController::resetn_method() {
    if (!resetn.read()) {
        if (!in_reset_) {
            in_reset_ = true;
            tail_end_ = sc_core::SC_ZERO_TIME;  // tail_cnt is reset by resetn (B1140)
            ++epoch_;
            reset_registers();
            lm_.reset();
            sys_.reset(true);
            observe_reset();
            bc_reset_pending_ = false;
            // Writes already issued cannot be recalled (M13): a capture in
            // flight turns into a reset drain that outlives the reset pin
            // until the DMA reports completion; an abort drain is superseded.
            disable_drain_pending_ = false;
            if (capture_in_flight_ || reset_drain_pending_) {
                reset_drain_pending_ = true;
                drain_req_ev_.notify(sc_core::SC_ZERO_TIME);
            }
            apply_phy_config();
            request_phy_reset();
        }
    } else {
        // Release (or a model started out of reset): the power-up PHY reset pulse.
        in_reset_ = false;
        ts_base_ = sc_core::sc_time_stamp();
        request_phy_reset();
    }
    sys_wake_ev_.notify(sc_core::SC_ZERO_TIME);
    update_irq();
}

void Csi2RxController::apply_phy_config() {
    const uint32_t v = phy_config_;
    adapter_.set_control(v & FM(PHY_CONFIG, PHY_ENABLE), v & FM(PHY_CONFIG, CL_ENABLE),
                         static_cast<uint8_t>((v & FM(PHY_CONFIG, DL_ENABLE)) >> FX1_CSI2_PHY_CONFIG_DL_ENABLE_SHIFT),
                         static_cast<uint8_t>((v & FM(PHY_CONFIG, FORCERXMODE)) >> FX1_CSI2_PHY_CONFIG_FORCERXMODE_SHIFT));
}

// ---------------------------------------------------------------- interrupts

void Csi2RxController::hw_raise_irq(unsigned bit, uint32_t source_epoch) {
    if (bit >= IRQ_COUNT) {
        SC_REPORT_ERROR("fx1/csi2/ctrl", "IRQ bit out of range");
        return;
    }
    if (source_epoch != epoch_ || suppressed()) return;  // C08
    irq_status_ |= 1u << bit;
    irq_set_time_[bit] = sc_core::sc_time_stamp();
    irq_set_valid_[bit] = true;
    update_irq();
}

void Csi2RxController::irq_method() {
    const bool on = !in_reset_ && (global_irq_enable_ & FM(GLOBAL_IRQ_ENABLE, GLOBAL_ENABLE)) &&
                    (irq_status_ & irq_enable_ & kIrqBits);
    irq.write(on);
}

void Csi2RxController::byteclk_monitor() {
    // soft_reset reaches Lane Management in the rxbyteclkhs domain: it acts on
    // byte-clock edges only (MAS Block 2); a request shorter than a byte-clock
    // period is held until an edge applies it (C20).
    if (in_reset_ || (core_config_ & FM(CORE_CONFIG, SOFT_RESET)) || bc_reset_pending_) {
        lm_.reset();
        ro_[FX1_CSI2_LANE_ALIGN_STATUS / 4] = 0;  // Lane Management status at its reset value
        ro_[FX1_CSI2_PROTOCOL_CONFIG / 4] &= ~FM(PROTOCOL_CONFIG, ACTIVE_LANES_APPLIED);  // active_lanes_reg reset (0)
        bc_reset_pending_ = false;
        return;
    }
    const unsigned enabled = adapter_.applied_lane_mask() & ((1u << cfg_.max_lanes) - 1);
    const bool quiet = suppressed();
    PpiSample in;
    in.skewcal = is1(w_.rxskewcalhs.read());
    for (unsigned i = 0; i < cfg_.max_lanes; ++i) {
        const sc_dt::sc_logic v = w_.rxvalidhs[i].read();
        in.valid[i] = is1(v);
        in.active[i] = is1(w_.rxactivehs[i].read());
        in.sync[i] = is1(w_.rxsynchs[i].read());
        in.errsync[i] = is1(w_.errsotsynchs[i].read());
        const sc_dt::sc_lv<8> d = w_.rxdatahs[i].read();
        if (d.is_01()) in.data[i] = static_cast<uint8_t>(d.to_uint());
        if ((enabled >> i & 1) && (!(v == sc_dt::SC_LOGIC_0 || v == sc_dt::SC_LOGIC_1) || (in.valid[i] && !d.is_01())))
            ++ppi_x_;  // X/Z on valid or on valid data: counted, treated as 0
        if (quiet || !(enabled >> i & 1)) continue;
        if (is1(w_.errsoths[i].read())) {
            lane_sot_err_ |= 1u << i;
            hw_raise_irq(IRQ_SOT_ERROR);
        }
        if (in.errsync[i]) {
            lane_sot_sync_err_ |= 1u << i;
            hw_raise_irq(IRQ_SOT_SYNC_ERROR);
        }
    }
    lm_.clock(in, protocol_config_ & FM(PROTOCOL_CONFIG, ACTIVE_LANES), glue_);
}

// ---------------------------------------------------------------- LM / PA event routing

// Configuration of the sys_clk domain, rebuilt after every CSR write (the MAS
// delivers each multi-bit field into sys_clk as a complete value).
void Csi2RxController::update_sys_config() {
    SysConfig& c = sys_cfg_;
    const uint32_t md = metadata_dt_config_;
    c.core_enable = core_config_ & FM(CORE_CONFIG, CORE_ENABLE);
    c.pa.metadata_dt = static_cast<uint8_t>(md & FM(METADATA_DT_CONFIG, METADATA_DT));
    c.pa.metadata_capture_en = md & FM(METADATA_DT_CONFIG, METADATA_CAPTURE_EN);
    c.pa.supported_vc_mask = 0x3;  // VC0 and VC1 (MAS14 Block 3); VC2/3 unsupported
    c.fc.metadata_capture_en = c.pa.metadata_capture_en;
    c.fc.fnum_check_en = md & FM(METADATA_DT_CONFIG, FNUM_CHECK_EN);
    c.fc.emb_extract_en = md & FM(METADATA_DT_CONFIG, EMB_EXTRACT_EN);
    c.fc.expected_width = static_cast<uint16_t>(expected_resolution_);
    c.fc.expected_height = static_cast<uint16_t>(expected_resolution_ >> 16);
    c.fc.record_id = metadata_record_id_;
    c.fc.emb_cfg = {emb_cfg0_, emb_cfg1_};
    c.fc.sensor_dual_vc = cfg_.sensor_exposures == 2;  // Event Source Select, sensor path (Q2)
    c.fc.vc_exposure_map = protocol_config_ & FM(PROTOCOL_CONFIG, VC_EXPOSURE_MAP);
    c.fc.tpg_dual_vc_en = tpg_control_ & FM(TPG_CONTROL, TPG_DUAL_VC_EN);
    c.fb.axis_enable = stream_config_ & FM(STREAM_CONFIG, AXIS_ENABLE);
    c.fb.stream_raw16 = stream_config_ & FM(STREAM_CONFIG, STREAM_FORMAT);  // CSR14 RD!G34: 1 = RAW16, 0 = packed
    c.fb.follow_dma_drop = stream_config_ & FM(STREAM_CONFIG, STREAM_FOLLOW_DMA_DROP);  // RD!G35 (behaviour: V4.3)
    c.fb.dma_enable = dma_control_ & FM(DMA_CONTROL, DMA_ENABLE);
    c.fb.dma_raw16 = dma_control_ & FM(DMA_CONTROL, DMA_FORMAT);  // M01: 1 = RAW16
    c.tpg.enable = tpg_control_ & FM(TPG_CONTROL, TPG_ENABLE);
    c.tpg.horizontal = tpg_control_ & FM(TPG_CONTROL, TPG_PATTERN);
    c.tpg.raw10 = tpg_control_ & FM(TPG_CONTROL, TPG_PIXEL_FORMAT);
    c.tpg.width = static_cast<uint16_t>(tpg_resolution_);
    c.tpg.height = static_cast<uint16_t>(tpg_resolution_ >> 16);
    c.tpg.hblank = static_cast<uint16_t>(tpg_blanking_);
    c.tpg.vblank = static_cast<uint16_t>(tpg_blanking_ >> 16);
    c.tpg.cfa = static_cast<uint8_t>((tpg_control_ & FM(TPG_CONTROL, TPG_CFA_ORDER)) >> FX1_CSI2_TPG_CONTROL_TPG_CFA_ORDER_SHIFT);
    c.tpg.dual_vc = tpg_control_ & FM(TPG_CONTROL, TPG_DUAL_VC_EN);
    DmaConfig& d = c.dma;
    d.enable = dma_control_ & FM(DMA_CONTROL, DMA_ENABLE);
    d.start = dma_control_ & FM(DMA_CONTROL, DMA_START);
    d.abort = dma_control_ & FM(DMA_CONTROL, DMA_ABORT);
    d.err_policy_release = dma_control_ & FM(DMA_CONTROL, ERR_FRAME_POLICY);
    d.base = {dma_buf0_, dma_buf1_};
    d.size = dma_size_;
    d.bytes_per_line = static_cast<uint16_t>((line_pitch_ & FM(LINE_PITCH, BYTES_PER_LINE)) >> FX1_CSI2_LINE_PITCH_BYTES_PER_LINE_SHIFT);
    d.line_padding = static_cast<uint8_t>((line_pitch_ & FM(LINE_PITCH, LINE_PADDING)) >> FX1_CSI2_LINE_PITCH_LINE_PADDING_SHIFT);
    d.qos = static_cast<uint8_t>((dma_attr_ & FM(DMA_ATTR, AWQOS)) >> FX1_CSI2_DMA_ATTR_AWQOS_SHIFT);
    d.max_burst_len = static_cast<uint8_t>((dma_attr_ & FM(DMA_ATTR, MAX_BURST_LEN)) >> FX1_CSI2_DMA_ATTR_MAX_BURST_LEN_SHIFT);
    d.prot = static_cast<uint8_t>((dma_attr_ & FM(DMA_ATTR, AWPROT)) >> FX1_CSI2_DMA_ATTR_AWPROT_SHIFT);
    d.max_outstanding = static_cast<uint8_t>(cfg_.max_outstanding);  // MAX_OUTSTANDING build parameter (RO)
    d.meta_area_size = meta_area_size_;
}

// Timestamp counter (B0923, migration D01/G32): 64 integer + 24 fractional
// bits, + TS_INCR at every sys_clk edge since resetn / full_reset; the integer
// part in ns. Edges are counted on the sys_clk grid (k x period), so the value
// does not depend on whether the datapath ran or slept in those cycles.
uint64_t Csi2RxController::timestamp_ns() const {
    const uint64_t p = cfg_.sys_clk_period.value();
    const uint64_t k = sc_core::sc_time_stamp().value() / p - ts_base_.value() / p;
    return static_cast<uint64_t>((static_cast<unsigned __int128>(k) * cfg_.ts_incr) >> 24);
}

void Csi2RxController::Glue::lm_word(const MergedWord& w) {
    if (!(c.core_config_ & FM(CORE_CONFIG, CORE_ENABLE))) return;  // CDC FIFO held flushed
    c.sys_.cdc_push(w, static_cast<uint64_t>(sc_core::sc_time_stamp() / sc_core::sc_time(1, sc_core::SC_PS)));
    c.sys_wake_ev_.notify(sc_core::SC_ZERO_TIME);
}

void Csi2RxController::Glue::lm_abort(bool sync_err, bool fifo_full, bool unarmed, uint8_t lane_sync_seen) {
    const uint32_t causes = FM(LANE_ALIGN_STATUS, ABORT_SYNC_ERR) | FM(LANE_ALIGN_STATUS, ABORT_FIFO_FULL) |
                            FM(LANE_ALIGN_STATUS, ABORT_UNARMED) | FM(LANE_ALIGN_STATUS, ABORT_LANE_SYNC_SEEN);
    const uint32_t v = (sync_err ? FM(LANE_ALIGN_STATUS, ABORT_SYNC_ERR) : 0) |
                       (fifo_full ? FM(LANE_ALIGN_STATUS, ABORT_FIFO_FULL) : 0) |
                       (unarmed ? FM(LANE_ALIGN_STATUS, ABORT_UNARMED) : 0) |
                       (uint32_t(lane_sync_seen & 0xF) << FX1_CSI2_LANE_ALIGN_STATUS_ABORT_LANE_SYNC_SEEN_SHIFT);
    if (c.gate_src()) return;
    c.hw_set_ro(FX1_CSI2_LANE_ALIGN_STATUS, causes, v);  // Lane Management status (Block 2)
    c.hw_count(Counter::LaneAbort);                       // gated events (Block 11)
    c.hw_raise_irq(IRQ_LANE_ALIGN_ABORT);
}

void Csi2RxController::Glue::lm_deskew_burst() {
    c.hw_set_ro(FX1_CSI2_LANE_ALIGN_STATUS, FM(LANE_ALIGN_STATUS, DESKEW_BURST_SEEN), ~0u);
}

void Csi2RxController::Glue::lm_state(LmState s) {
    c.hw_set_ro(FX1_CSI2_LANE_ALIGN_STATUS, FM(LANE_ALIGN_STATUS, LM_FSM_STATE), static_cast<uint32_t>(s));
}

void Csi2RxController::Glue::lm_lanes_applied(unsigned enc) {
    c.hw_set_ro(FX1_CSI2_PROTOCOL_CONFIG, FM(PROTOCOL_CONFIG, ACTIVE_LANES_APPLIED),
                enc << FX1_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT);
}

void Csi2RxController::Glue::pa_beat(const PayloadBeat& b) {
    if (c.sink_) c.sink_->beat(b);
}

void Csi2RxController::Glue::pa_error(PaError e, int vc, unsigned) {
    // ERROR_CAPTURE is written by the Error Capture Unit of the sys_clk domain
    // (sys_error_capture); here only IRQ_STATUS and the counters.
    switch (e) {
    case PaError::Ecc1:
        c.hw_raise_irq(IRQ_ECC_1BIT);
        c.hw_count(Counter::Ecc1);
        break;
    case PaError::Ecc2:
        c.hw_raise_irq(IRQ_ECC_2BIT);
        c.hw_count(Counter::Ecc2);
        break;
    case PaError::Crc:
        c.hw_raise_irq(IRQ_CRC_ERROR);
        c.hw_count(Counter::Crc);
        break;
    case PaError::Wc: c.hw_raise_irq(IRQ_WC_CORRUPTION); break;
    case PaError::UnsupportedDt: c.hw_raise_irq(IRQ_UNSUPPORTED_DT); break;
    case PaError::FrameSync: c.hw_raise_irq((vc & 1) ? IRQ_FRAME_SYNC_ERR_VC1 : IRQ_FRAME_SYNC_ERR_VC0); break;
    case PaError::FrameLevel: c.hw_raise_irq((vc & 1) ? IRQ_FRAME_LEVEL_ERR_VC1 : IRQ_FRAME_LEVEL_ERR_VC0); break;
    case PaError::LaneAbort: break;  // IRQ 19 raised by Lane Management
    }
}

void Csi2RxController::Glue::pa_packet_done() { c.hw_count(Counter::Packet); }

void Csi2RxController::Glue::pa_frame_start(unsigned vc, uint16_t n) {
    if (c.sink_) c.sink_->frame_start(vc, n);
}

void Csi2RxController::Glue::pa_frame_end(unsigned vc, uint16_t n) {
    if (c.sink_) c.sink_->frame_end(vc, n);
}

void Csi2RxController::Glue::pa_gsp(uint8_t vc, uint8_t dt, uint16_t data) { c.hw_gsp_push(vc, dt, data); }

void Csi2RxController::Glue::pa_null_blank() {
    if (!c.gate_src()) c.hw_set_ro(FX1_CSI2_CORE_STATUS, FM(CORE_STATUS, NULL_BLANK_SEEN), ~0u);
}

void Csi2RxController::Glue::pa_vc_unsupported() {
    if (!c.gate_src()) c.hw_set_ro(FX1_CSI2_CORE_STATUS, FM(CORE_STATUS, VC_UNSUPPORTED_SEEN), ~0u);
}

// ---------------------------------------------------------------- sys_clk domain

void Csi2RxController::SysGlue::sys_line_buffer_full() { c.hw_raise_irq(IRQ_LINE_BUFFER_FULL); }

void Csi2RxController::SysGlue::sys_line_buffer_overflow() {
    if (c.suppressed()) return;
    c.ro_[FX1_CSI2_BUFFER_STATUS / 4] |= FM(BUFFER_STATUS, LINEBUF_OVERFLOW);  // sticky, cleared by soft_reset
    c.hw_raise_irq(IRQ_BUFFER_OVERFLOW);
}

void Csi2RxController::SysGlue::sys_cdc_overflow() {
    // C25: a word lost between Lane Management and Packet Analyzer; the burst is
    // replaced by an abort marker (lane abort at its position in the stream).
    SC_REPORT_WARNING("fx1/csi2/ctrl", "receive FIFO overflow: sys_clk slower than the merged word rate");
    c.hw_raise_irq(IRQ_BUFFER_OVERFLOW);
}

void Csi2RxController::SysGlue::sys_frame_dropped() {
    c.hw_count(Counter::FrameDrop);
    c.hw_raise_irq(IRQ_FRAME_DROPPED);
}

// Every capture that ends counts (RD!G87); one that was not dropped publishes
// its lead-FS timestamp together with frame_received (RD!G123, RD!G183,
// migration D01/D02, supersedes C30/C34/D06).
void Csi2RxController::SysGlue::sys_capture_end(uint16_t, bool done, uint64_t timestamp_ns) {
    // FRAME_COUNT and TIMESTAMP belong to the datapath, not to Block 11: only
    // a reset in progress stops them; frame_received goes through the gate.
    if (c.gate_src()) return;
    c.hw_count(Counter::Frame);
    if (done) {
        c.hw_latch_timestamp_ns(timestamp_ns);
        c.hw_raise_irq(IRQ_FRAME_RECEIVED);
    }
}

void Csi2RxController::SysGlue::sys_error_capture(uint32_t value) {
    if (!c.suppressed()) c.ro_[FX1_CSI2_ERROR_CAPTURE / 4] = value;
}

void Csi2RxController::SysGlue::sys_meta_overflow() { c.hw_meta_overflow(); }

void Csi2RxController::hw_meta_overflow() {
    if (suppressed()) return;
    uint32_t& bs = ro_[FX1_CSI2_BUFFER_STATUS / 4];
    // RD!G121: IRQ 13 "for meta_overflow, which is sticky, only on the first
    // loss after a soft reset" (V8).
    const bool first = !(bs & FM(BUFFER_STATUS, META_OVERFLOW));
    bs |= FM(BUFFER_STATUS, META_OVERFLOW);  // sticky, cleared by soft_reset
    if (first) hw_raise_irq(IRQ_BUFFER_OVERFLOW);
}

// TS_INCR = 2^24 x period_ns (B0227/R42). The period is an sc_time, a multiple
// of the time resolution: a non-integer period (224 MHz: 4.464285.. ns, MAS
// 0x0476_DB6E) is rounded to it, so one LSB of TS_INCR plus one resolution
// step of the period is allowed.
bool Csi2RxController::ts_incr_matches(const sc_core::sc_time& period, uint32_t ts_incr) {
    const double want = period.to_seconds() * 1e9 * 16777216.0;
    const double tol = 1.0 + sc_core::sc_get_time_resolution().to_seconds() * 1e9 * 16777216.0;
    return ts_incr != 0 && want - double(ts_incr) <= tol && double(ts_incr) - want <= tol;
}

void Csi2RxController::SysGlue::sys_published(unsigned vc, const FrameInfo& f) {
    const bool v1 = vc & 1;
    c.hw_set_ro(v1 ? FX1_CSI2_VC1_IMAGE_INFO1 : FX1_CSI2_VC0_IMAGE_INFO1, ~0u,
                f.byte_count | uint32_t(f.line_count) << FX1_CSI2_VC0_IMAGE_INFO1_LINE_COUNT_SHIFT);
    c.hw_set_ro(v1 ? FX1_CSI2_VC1_IMAGE_INFO2 : FX1_CSI2_VC0_IMAGE_INFO2,
                FM(VC0_IMAGE_INFO2, DATA_TYPE) | FM(VC0_IMAGE_INFO2, WIDTH_MISMATCH) | FM(VC0_IMAGE_INFO2, HEIGHT_MISMATCH),
                (f.data_type & 0x3Fu) | (f.width_mismatch ? FM(VC0_IMAGE_INFO2, WIDTH_MISMATCH) : 0) |
                    (f.height_mismatch ? FM(VC0_IMAGE_INFO2, HEIGHT_MISMATCH) : 0));
    if (v1) {
        c.hw_set_ro(FX1_CSI2_EMBEDDED_DATA_INFO_VC1,
                    FM(EMBEDDED_DATA_INFO_VC1, EMBEDDED_WORD_COUNT_VC1) | FM(EMBEDDED_DATA_INFO_VC1, EMBEDDED_LINE_COUNT_VC1),
                    f.emb_words | uint32_t(f.emb_lines) << FX1_CSI2_EMBEDDED_DATA_INFO_VC1_EMBEDDED_LINE_COUNT_VC1_SHIFT);
    } else {
        c.hw_set_ro(FX1_CSI2_EMBEDDED_DATA_INFO_VC0,
                    FM(EMBEDDED_DATA_INFO_VC0, EMBEDDED_WORD_COUNT_VC0) | FM(EMBEDDED_DATA_INFO_VC0, EMBEDDED_LINE_COUNT_VC0),
                    f.emb_words | uint32_t(f.emb_lines) << FX1_CSI2_EMBEDDED_DATA_INFO_VC0_EMBEDDED_LINE_COUNT_VC0_SHIFT);
    }
    c.hw_set_ro(v1 ? FX1_CSI2_EMB_EXTRACT_VC1_VAL0 : FX1_CSI2_EMB_EXTRACT_VC0_VAL0, ~0u, f.extract[0]);
    c.hw_set_ro(v1 ? FX1_CSI2_EMB_EXTRACT_VC1_VAL1 : FX1_CSI2_EMB_EXTRACT_VC0_VAL1, ~0u, f.extract[1]);
}

void Csi2RxController::SysGlue::sys_resolution_mismatch(unsigned) { c.hw_raise_irq(IRQ_RESOLUTION_MISMATCH); }
void Csi2RxController::SysGlue::sys_err_wc_align() { c.hw_raise_irq(IRQ_ERR_WC_ALIGN); }
void Csi2RxController::SysGlue::sys_fmtbridge_overflow() { c.hw_raise_irq(IRQ_FMTBRIDGE_OVERFLOW); }
void Csi2RxController::SysGlue::sys_frame_num_err(unsigned) { c.hw_raise_irq(IRQ_FRAME_NUM_SEQ_ERR); }

// ---------------------------------------------------------------- DMA register side

void Csi2RxController::DmaGlue::dma_set_buffer(unsigned side, BufState s, uint16_t frame_id) {
    if (frame_id) c.hw_set_buffer(side, s, frame_id);
    else c.buf_[side & 1] = s;  // FRAME_ID unchanged
}

void Csi2RxController::DmaGlue::dma_set_last_valid_line(unsigned side, uint16_t line) {
    const uint32_t mask = side ? FM(BUFFER_ERROR_INFO, BUF1_LAST_VALID_LINE) : FM(BUFFER_ERROR_INFO, BUF0_LAST_VALID_LINE);
    const unsigned shift = side ? FX1_CSI2_BUFFER_ERROR_INFO_BUF1_LAST_VALID_LINE_SHIFT : FX1_CSI2_BUFFER_ERROR_INFO_BUF0_LAST_VALID_LINE_SHIFT;
    c.hw_set_ro(FX1_CSI2_BUFFER_ERROR_INFO, mask, uint32_t(line) << shift);
}

void Csi2RxController::DmaGlue::dma_set_active_buffer(unsigned side) {
    c.hw_set_ro(FX1_CSI2_DMA_STATUS, FM(DMA_STATUS, ACTIVE_BUFFER), uint32_t(side & 1) << FX1_CSI2_DMA_STATUS_ACTIVE_BUFFER_SHIFT);
}

// dma_busy (M17); the end of busy is the end of any reset or disable drain.
void Csi2RxController::DmaGlue::dma_busy(bool busy) {
    c.capture_in_flight_ = busy;
    if (!busy) c.hw_drain_complete();
}

void Csi2RxController::DmaGlue::dma_buf_done(bool ok, uint32_t) { c.hw_raise_irq(ok ? IRQ_BUF_DONE_OK : IRQ_BUF_DONE_ERR); }

// dma_buffer_overflow (B1334/R28): IRQ 13 on every loss event (D19) and the
// sticky BUFFER_STATUS.dma_overflow (bit 19, RD!G93, cleared by soft_reset).
void Csi2RxController::DmaGlue::dma_overflow(uint32_t) {
    if (c.suppressed()) return;
    c.ro_[FX1_CSI2_BUFFER_STATUS / 4] |= FM(BUFFER_STATUS, DMA_OVERFLOW);
    c.hw_raise_irq(IRQ_BUFFER_OVERFLOW);
}

// One SLVERR / DECERR response (B1384): IRQ 18, the counter; AXI_FAULT_TRACE
// and AXI_FAULT_ADDR hold the first faulting response since the last soft
// reset (RD!G240/G243, G09).
void Csi2RxController::DmaGlue::dma_axi_error(uint8_t awid, uint8_t resp, uint32_t addr, uint32_t) {
    if (!c.axi_fault_latched_) {
        c.axi_fault_latched_ = true;
        c.hw_set_ro(FX1_CSI2_AXI_FAULT_TRACE, FM(AXI_FAULT_TRACE, AWID) | FM(AXI_FAULT_TRACE, RESP),
                    uint32_t(awid) << FX1_CSI2_AXI_FAULT_TRACE_AWID_SHIFT | uint32_t(resp & 3) << FX1_CSI2_AXI_FAULT_TRACE_RESP_SHIFT);
        c.hw_set_ro(FX1_CSI2_AXI_FAULT_ADDR, ~0u, addr);
    }
    c.hw_count(resp == 3 ? Counter::AxiDecerr : Counter::AxiSlverr);
    c.hw_raise_irq(IRQ_AXI_WRITE_ERROR);
}

// One write lane of the AXI Engine in the mm_aclk domain (B1387). The lane
// takes the next command (metadata first, MAX_OUTSTANDING writes in flight),
// sends its beats on the shared W channel one burst at a time in AW order,
// then the AXI4 write (one TLM transaction with byte enables = WSTRB); the
// target adds its own latency. A SKIP pops its beats without a write.
void Csi2RxController::dma_thread() {
    for (;;) {
        DmaCmd cmd;
        while (!sys_.dma().take_cmd(cmd)) wait(dma_wake_ev_);
        if (cmd.skip) {
            sys_wake_ev_.notify(sc_core::SC_ZERO_TIME);
            continue;
        }
        dma_wake_ev_.notify(sc_core::SC_ZERO_TIME);  // another lane may take the next command
        const sc_core::sc_time now = sc_core::sc_time_stamp();
        const sc_core::sc_time start = w_free_ > now ? w_free_ : now;
        w_free_ = start + cfg_.mm_clk_period * double(cmd.beats);
        wait(w_free_ - now);
        tlm::tlm_generic_payload p;
        Csi2AxiExtension ext;
        ext.awid = cmd.awid();
        ext.awlen = static_cast<uint8_t>(cmd.beats - 1);
        ext.awqos = cmd.qos;
        ext.awprot = cmd.prot;
        uint8_t last = 0;
        for (unsigned i = 0; i < 8; ++i)
            if (cmd.strb[(cmd.beats - 1) * 8 + i]) last = static_cast<uint8_t>(last | (1u << i));
        ext.last_wstrb = last;
        p.set_command(tlm::TLM_WRITE_COMMAND);
        p.set_address(cmd.addr);
        p.set_data_ptr(cmd.data.data());
        p.set_data_length(static_cast<unsigned>(cmd.data.size()));
        p.set_streaming_width(static_cast<unsigned>(cmd.data.size()));
        bool all = true;
        for (uint8_t e : cmd.strb) all = all && e;
        if (all) {
            p.set_byte_enable_ptr(nullptr);
        } else {
            p.set_byte_enable_ptr(cmd.strb.data());
            p.set_byte_enable_length(static_cast<unsigned>(cmd.strb.size()));
        }
        p.set_dmi_allowed(false);
        p.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);
        p.set_extension(&ext);
        sc_core::sc_time d = sc_core::SC_ZERO_TIME;
        if (dma_socket.size() > 0) dma_socket->b_transport(p, d);
        else p.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
        p.clear_extension(&ext);
        if (d != sc_core::SC_ZERO_TIME) wait(d);
        const tlm::tlm_response_status r = p.get_response_status();
        // AXI BRESP: OKAY 0, SLVERR 2, DECERR 3 (address error).
        const uint8_t resp = r == tlm::TLM_OK_RESPONSE ? 0 : r == tlm::TLM_ADDRESS_ERROR_RESPONSE ? 3 : 2;
        sys_.dma().complete(cmd, resp);
        sys_.resolve_ledger();
        sys_wake_ev_.notify(sc_core::SC_ZERO_TIME);  // the completion token is read in sys_clk
        dma_wake_ev_.notify(sc_core::SC_ZERO_TIME);
    }
}

// sys_clk edges on the grid k * period. While the datapath is quiescent and
// held, the thread sleeps until an input (merged word, CSR write, reset)
// wakes it (C26); this does not change any cycle the datapath would execute.
void Csi2RxController::sys_thread() {
    const uint64_t period = cfg_.sys_clk_period.value();
    for (;;) {
        const bool held = in_reset_ || (core_config_ & FM(CORE_CONFIG, SOFT_RESET));
        if (held || sys_.quiescent(sys_cfg_)) {
            wait(sys_wake_ev_);
            continue;
        }
        const uint64_t now = sc_core::sc_time_stamp().value();
        uint64_t next = (now + period - 1) / period * period;
        if (any_edge_ && next <= last_edge_.value()) next = last_edge_.value() + period;
        if (next > now) wait(sc_core::sc_time::from_value(next - now));
        last_edge_ = sc_core::sc_time_stamp();
        any_edge_ = true;
        if (in_reset_ || (core_config_ & FM(CORE_CONFIG, SOFT_RESET))) continue;  // reset during the wait
        sys_.cycle(sys_cfg_, static_cast<uint64_t>(last_edge_ / sc_core::sc_time(1, sc_core::SC_PS)), timestamp_ns());
        if (sys_.dma().cmd_ready()) dma_wake_ev_.notify(sc_core::SC_ZERO_TIME);
    }
}

// IRQ_STATUS.stop_state (bit 11): rising edge of PHY_STATUS.cl_stopstate, the
// clock lane entering Stop State (CSR14 RD!G119, V5.3, gap G14). Per-lane Stop
// State is reported in LANE_STATUS only.
void Csi2RxController::stopstate_monitor() {
    const bool now = is1(w_.stopstateclk.read());
    if (now && !cl_stop_prev_) hw_raise_irq(IRQ_STOP_STATE);
    cl_stop_prev_ = now;
}

// ---------------------------------------------------------------- hw_* interface

void Csi2RxController::hw_count(Counter c, uint32_t n) {
    // The counters of Interrupt & Error Aggregator (Block 11: packet, ECC, CRC,
    // frame drop, lane abort) count gated events (Reset Gate, B1137);
    // frame_count comes from the sys_clk datapath (Block 14 port 57) and is not
    // behind the gate: only a reset in progress stops it; AXI_ERROR_COUNT is
    // kept by the DMA (Block 13, B1159/R48), outside the gate (V5.2).
    const bool axi = c == Counter::AxiSlverr || c == Counter::AxiDecerr;
    if (!axi && (c == Counter::Frame ? gate_src() : suppressed())) return;
    switch (c) {
    case Counter::Packet: cnt_.packet += n; break;  // wraps 0xFFFF_FFFF -> 0 (RD!G85, migration D04)
    case Counter::Frame: cnt_.frame = sat_add(cnt_.frame, n, 0xFFFFFFFFu); break;
    case Counter::Crc: cnt_.crc = sat_add(cnt_.crc, n, 0xFFFFFFFFu); break;
    case Counter::FrameDrop: cnt_.frame_drop = sat_add(cnt_.frame_drop, n, 0xFFFFFFFFu); break;
    case Counter::Ecc1: cnt_.ecc1 = static_cast<uint16_t>(sat_add(cnt_.ecc1, n, 0xFFFFu)); break;
    case Counter::Ecc2: cnt_.ecc2 = static_cast<uint16_t>(sat_add(cnt_.ecc2, n, 0xFFFFu)); break;
    case Counter::LaneAbort: cnt_.lane_abort = static_cast<uint16_t>(sat_add(cnt_.lane_abort, n, 0xFFFFu)); break;
    case Counter::AxiSlverr: cnt_.axi_slverr = static_cast<uint16_t>(sat_add(cnt_.axi_slverr, n, 0xFFFFu)); break;
    case Counter::AxiDecerr: cnt_.axi_decerr = static_cast<uint16_t>(sat_add(cnt_.axi_decerr, n, 0xFFFFu)); break;
    }
}

void Csi2RxController::hw_set_ro(uint32_t offset, uint32_t mask, uint32_t value) {
    const uint32_t owned = offset < 0x100 && !(offset & 3) ? hw_owned_mask(offset) : 0;
    if (mask & ~owned) {
        SC_REPORT_ERROR("fx1/csi2/ctrl", "hw_set_ro: bits not owned by the datapath");
        return;
    }
    uint32_t& r = ro_[offset / 4];
    r = (r & ~mask) | (value & mask);
}

bool Csi2RxController::hw_gsp_push(uint8_t vc, uint8_t dt, uint16_t data) {
    if (gsp_.size() >= cfg_.gsp_fifo_depth) {
        // sp_ovf_g is a gated event (B1137): the sticky and IRQ 13 alike.
        if (!suppressed()) ro_[FX1_CSI2_BUFFER_STATUS / 4] |= FM(BUFFER_STATUS, SP_FIFO_OVERFLOW);
        hw_raise_irq(IRQ_BUFFER_OVERFLOW);
        return false;
    }
    gsp_.push_back((uint32_t(data) << FX1_CSI2_GENERIC_SHORT_PACKET_DATA_SHIFT) |
                   (uint32_t(vc & 3) << FX1_CSI2_GENERIC_SHORT_PACKET_VIRTUAL_CHANNEL_SHIFT) | (dt & 0x3Fu));
    return true;
}

void Csi2RxController::hw_latch_timestamp() { hw_latch_timestamp_ns(timestamp_ns()); }

void Csi2RxController::hw_latch_timestamp_ns(uint64_t ns) {
    ts_lo_ = static_cast<uint32_t>(ns);
    ts_hi_ = static_cast<uint32_t>(ns >> 32);
}

void Csi2RxController::hw_set_buffer(unsigned side, BufState s, uint16_t frame_id) {
    if (side > 1) return;
    buf_[side] = s;
    const uint32_t mask = side ? FM(FRAME_ID, FRAME_ID_BUF1) : FM(FRAME_ID, FRAME_ID_BUF0);
    const unsigned shift = side ? FX1_CSI2_FRAME_ID_FRAME_ID_BUF1_SHIFT : FX1_CSI2_FRAME_ID_FRAME_ID_BUF0_SHIFT;
    uint32_t& r = ro_[FX1_CSI2_FRAME_ID / 4];
    r = (r & ~mask) | ((uint32_t(frame_id) << shift) & mask);
}

// ---------------------------------------------------------------- register file

uint32_t Csi2RxController::csr_read(uint32_t word, bool side_effects) {
    const uint32_t ro = ro_[word / 4];
    switch (word) {
    case FX1_CSI2_IP_VERSION: return cfg_.ip_version;
    case FX1_CSI2_CORE_CONFIG: return core_config_ & RWM(CORE_CONFIG);
    case FX1_CSI2_PROTOCOL_CONFIG: {
        const uint32_t enc = cfg_.max_lanes == 1 ? 0u : cfg_.max_lanes == 2 ? 1u : 3u;
        return (protocol_config_ & RWM(PROTOCOL_CONFIG)) | (enc << FX1_CSI2_PROTOCOL_CONFIG_MAX_LANES_SHIFT) |
               (ro & FM(PROTOCOL_CONFIG, ACTIVE_LANES_APPLIED));
    }
    case FX1_CSI2_PHY_CONFIG: return phy_config_;
    case FX1_CSI2_METADATA_DT_CONFIG: return metadata_dt_config_;
    case FX1_CSI2_STREAM_CONFIG: return stream_config_;
    case FX1_CSI2_EXPECTED_RESOLUTION: return expected_resolution_;
    case FX1_CSI2_CORE_STATUS: {
        const TpgMux& mux = sys_.tpg_mux();
        return ro | (reset_in_progress() ? FM(CORE_STATUS, RESET_IN_PROGRESS) : 0) |
               (sys_.line_buffer().full() ? FM(CORE_STATUS, LINE_BUFFER_FULL) : 0) |
               (mux.active_sel() ? FM(CORE_STATUS, ACTIVE_SRC) : 0) |
               (mux.switch_pending() ? FM(CORE_STATUS, SRC_SWITCH_PENDING) : 0) |
               (!gsp_.empty() ? FM(CORE_STATUS, SP_FIFO_NOT_EMPTY) : 0) |
               (gsp_.size() >= cfg_.gsp_fifo_depth ? FM(CORE_STATUS, SP_FIFO_FULL) : 0) |
               (dt_conflict_ ? FM(CORE_STATUS, DT_CONFLICT) : 0);
    }
    case FX1_CSI2_PHY_STATUS:
        // cl_ulps (bit 1, CSR14 RD!G54): inverse of the clock lane UlpsActiveNot,
        // 1 from ULPS entry until Mark-1. The delivered macro top (src/top/
        // mipirxphy) does not export it; the VP reads the internal receiver
        // core net through the wrapper (D74: VP integration deviation, OQ10
        // open for silicon). The PPI output is taken only once the PHY has
        // finished its start-up (init_done): in shutdown the core drives it 0
        // although no lane is in ULPS, and the field resets to 0. Only a
        // driven 0 sets the bit; X / Z read 0, not a confirmed ULPS state.
        // cl_ulps_line (bit 3, RD!G56) is the inverse of cl_ulpsclknot: 1 from
        // ULPS entry until Stop State after the wake-up (B1504).
        return (is1(w_.stopstateclk.read()) ? FM(PHY_STATUS, CL_STOPSTATE) : 0) |
               (is1(w_.rxclkactivehs.read()) ? FM(PHY_STATUS, CL_RXCLKACTIVEHS) : 0) |
               (adapter_.init_done() && w_.clk_ulps_active_not() == sc_dt::SC_LOGIC_0 ? FM(PHY_STATUS, CL_ULPS) : 0) |
               (w_.rxulpsclknot.read() == sc_dt::SC_LOGIC_0 ? FM(PHY_STATUS, CL_ULPS_LINE) : 0) |
               (adapter_.init_done() ? FM(PHY_STATUS, INIT_DONE) : 0);
    case FX1_CSI2_LANE_STATUS: {
        uint32_t v = 0;
        const bool skew = is1(w_.rxskewcalhs.read());  // one common signal (contract §2.1)
        for (unsigned i = 0; i < cfg_.max_lanes; ++i) {
            const unsigned base = 8 * i;
            if (is1(w_.stopstatedata[i].read())) v |= 1u << base;
            if (lane_sot_err_ >> i & 1) v |= 1u << (base + 1);
            if (lane_sot_sync_err_ >> i & 1) v |= 1u << (base + 2);
            if (skew && (adapter_.applied_lane_mask() >> i & 1)) v |= 1u << (base + 3);
        }
        return v;
    }
    case FX1_CSI2_PACKET_COUNT: return cnt_.packet;
    case FX1_CSI2_FRAME_COUNT: return cnt_.frame;
    case FX1_CSI2_BUFFER_STATUS: return ro | (sys_.line_buffer().fill() & FM(BUFFER_STATUS, LINEBUF_FILL));
    case FX1_CSI2_LANE_ALIGN_STATUS: return ro;
    case FX1_CSI2_GLOBAL_IRQ_ENABLE: return global_irq_enable_;
    case FX1_CSI2_IRQ_STATUS: return irq_status_;
    case FX1_CSI2_IRQ_ENABLE: return irq_enable_;
    case FX1_CSI2_ECC_ERROR_COUNT: return cnt_.ecc1 | (uint32_t(cnt_.ecc2) << 16);
    case FX1_CSI2_CRC_ERROR_COUNT: return cnt_.crc;
    case FX1_CSI2_FRAME_DROP_COUNT: return cnt_.frame_drop;
    case FX1_CSI2_LANE_ABORT_COUNT: return cnt_.lane_abort;
    case FX1_CSI2_GENERIC_SHORT_PACKET: {
        if (gsp_.empty()) return 0;
        const uint32_t v = gsp_.front();
        if (side_effects) gsp_.pop_front();  // D12: bus read pops, debug read peeks
        return v;
    }
    case FX1_CSI2_METADATA_RECORD_ID: return metadata_record_id_;
    case FX1_CSI2_TIMESTAMP_LO:
        if (side_effects) ts_hi_shadow_ = ts_hi_;  // C06
        return ts_lo_;
    case FX1_CSI2_TIMESTAMP_HI: return ts_hi_shadow_;
    case FX1_CSI2_DMA_CONTROL: return dma_control_;
    case FX1_CSI2_DMA_BUFFER0_ADDR: return dma_buf0_;
    case FX1_CSI2_DMA_BUFFER1_ADDR: return dma_buf1_;
    case FX1_CSI2_DMA_BUFFER_SIZE: return dma_size_;
    case FX1_CSI2_DMA_ATTR:
        return (dma_attr_ & RWM(DMA_ATTR)) |
               ((uint32_t(cfg_.max_outstanding) << FX1_CSI2_DMA_ATTR_MAX_OUTSTANDING_SHIFT) & FM(DMA_ATTR, MAX_OUTSTANDING));
    case FX1_CSI2_DMA_STATUS:
        return (ro & FM(DMA_STATUS, ACTIVE_BUFFER)) |
               ((capture_in_flight_ || reset_drain_pending_) ? FM(DMA_STATUS, DMA_BUSY) : 0);  // M17
    case FX1_CSI2_LINE_PITCH: return line_pitch_;
    case FX1_CSI2_META_AREA_SIZE: return meta_area_size_;
    case FX1_CSI2_BUFFER_OWNERSHIP:
        return (uint32_t(buf_[0]) << FX1_CSI2_BUFFER_OWNERSHIP_BUF0_STATE_SHIFT) |
               (uint32_t(buf_[1]) << FX1_CSI2_BUFFER_OWNERSHIP_BUF1_STATE_SHIFT);
    case FX1_CSI2_BUFFER_RELEASE: return 0;  // WO
    case FX1_CSI2_TPG_CONTROL: return tpg_control_;
    case FX1_CSI2_AXI_ERROR_COUNT: return cnt_.axi_slverr | (uint32_t(cnt_.axi_decerr) << 16);
    case FX1_CSI2_TPG_RESOLUTION: return tpg_resolution_;
    case FX1_CSI2_TPG_BLANKING: return tpg_blanking_;
    case FX1_CSI2_EMB_EXTRACT_CFG0: return emb_cfg0_;
    case FX1_CSI2_EMB_EXTRACT_CFG1: return emb_cfg1_;
    // Latched hardware words.
    case FX1_CSI2_VC0_IMAGE_INFO1: case FX1_CSI2_VC0_IMAGE_INFO2: case FX1_CSI2_VC1_IMAGE_INFO1:
    case FX1_CSI2_VC1_IMAGE_INFO2: case FX1_CSI2_EMBEDDED_DATA_INFO_VC0: case FX1_CSI2_EMBEDDED_DATA_INFO_VC1:
    case FX1_CSI2_FRAME_ID: case FX1_CSI2_BUFFER_ERROR_INFO: case FX1_CSI2_ERROR_CAPTURE:
    case FX1_CSI2_AXI_FAULT_TRACE: case FX1_CSI2_AXI_FAULT_ADDR: case FX1_CSI2_EMB_EXTRACT_VC0_VAL0:
    case FX1_CSI2_EMB_EXTRACT_VC0_VAL1: case FX1_CSI2_EMB_EXTRACT_VC1_VAL0: case FX1_CSI2_EMB_EXTRACT_VC1_VAL1:
        return ro;
    default: return 0;  // reserved offset inside the decoded range (D07)
    }
}

void Csi2RxController::csr_write(uint32_t word, uint32_t value, uint32_t lanes) {
    switch (word) {
    case FX1_CSI2_CORE_CONFIG: {
        if (lanes & value & FM(CORE_CONFIG, FULL_RESET)) {  // WO command, D-PHY + datapath + registers
            start_reset(true);
            break;
        }
        const uint32_t old = core_config_;
        core_config_ = merge(old, value, lanes, RWM(CORE_CONFIG));
        const uint32_t soft = FM(CORE_CONFIG, SOFT_RESET), en = FM(CORE_CONFIG, CORE_ENABLE);
        if ((core_config_ & soft) && !(old & soft)) start_reset(false);
        if (!(core_config_ & soft) && (old & soft) && !adapter_.reset_pulse_active())
            tail_end_ = sc_core::sc_time_stamp() + cfg_.sys_clk_period * cfg_.rst_tail_cycles;  // RST_TAIL
        if ((old & en) && !(core_config_ & en)) {
            disable_cause();      // M16/M17: drain flag while a capture is in flight
            sys_.core_disable();  // Packet FSM held idle, contexts cleared, receive FIFO flushed; DMA abort
            sys_.resolve_ledger();
        }
        break;
    }
    case FX1_CSI2_PROTOCOL_CONFIG:
        protocol_config_ = merge(protocol_config_, value, lanes, RWM(PROTOCOL_CONFIG));
        warn_map_under_tpg();
        break;
    case FX1_CSI2_PHY_CONFIG: {
        phy_config_ = merge(phy_config_, value, lanes, phy_rw_mask());
        if (lanes & value & FM(PHY_CONFIG, DPHY_RST_REQ)) request_phy_reset();
        apply_phy_config();
        break;
    }
    case FX1_CSI2_METADATA_DT_CONFIG: metadata_dt_config_ = merge(metadata_dt_config_, value, lanes, RWM(METADATA_DT_CONFIG));
        update_dt_conflict();
        break;
    case FX1_CSI2_STREAM_CONFIG: {
        const uint32_t old = stream_config_;
        stream_config_ = merge(old, value, lanes, RWM(STREAM_CONFIG));
        // MAS Block 8: stream_format is not shadowed; changed only while the path is disabled.
        if (((old ^ stream_config_) & FM(STREAM_CONFIG, STREAM_FORMAT)) &&
            ((old | stream_config_) & FM(STREAM_CONFIG, AXIS_ENABLE)))
            SC_REPORT_WARNING("fx1/csi2/ctrl", "STREAM_CONFIG.stream_format changed while axis_enable = 1: unsupported");
        break;
    }
    case FX1_CSI2_EXPECTED_RESOLUTION: expected_resolution_ = merge(expected_resolution_, value, lanes, RWM(EXPECTED_RESOLUTION)); break;
    case FX1_CSI2_GLOBAL_IRQ_ENABLE:
        global_irq_enable_ = merge(global_irq_enable_, value, lanes, RWM(GLOBAL_IRQ_ENABLE));
        break;
    case FX1_CSI2_IRQ_STATUS: {
        // RW1C; an event at the same simulation time keeps its flag (C02).
        const uint32_t clr = value & lanes & kIrqBits;
        const sc_core::sc_time now = sc_core::sc_time_stamp();
        for (unsigned b = 0; b < IRQ_COUNT; ++b)
            if ((clr >> b & 1) && !(irq_set_valid_[b] && irq_set_time_[b] == now)) irq_status_ &= ~(1u << b);
        // B1489 / B1522: the write response is held until every bit written
        // with 1 reads 0, at most IRQ_CLR_TIMEOUT lite_aclk cycles. A set that
        // won keeps its bit at 1 for the whole bound (the VP shows the cleared
        // value at once otherwise: no extra delay).
        if (irq_status_ & clr) resp_hold_ = cfg_.lite_clk_period * cfg_.irq_clr_timeout_cycles;
        break;
    }
    case FX1_CSI2_IRQ_ENABLE: irq_enable_ = merge(irq_enable_, value, lanes, RWM(IRQ_ENABLE)); break;
    case FX1_CSI2_METADATA_RECORD_ID: metadata_record_id_ = merge(metadata_record_id_, value, lanes, RWM(METADATA_RECORD_ID)); break;
    case FX1_CSI2_DMA_CONTROL: {
        const uint32_t old = dma_control_;
        dma_control_ = merge(old, value, lanes, RWM(DMA_CONTROL));
        // M09 / MAS Block 8: dma_format is not latched; changed only with dma_enable = 0 and the DMA idle.
        if (((old ^ dma_control_) & FM(DMA_CONTROL, DMA_FORMAT)) &&
            (((old | dma_control_) & FM(DMA_CONTROL, DMA_ENABLE)) || capture_in_flight_))
            SC_REPORT_WARNING("fx1/csi2/ctrl", "DMA_CONTROL.dma_format changed while the DMA is enabled or busy: unsupported");
        // dma_enable 1 -> 0 / dma_abort: the Buffer FSMs abort the buffers in
        // ST_WRITE at the next sys_clk edge (B1383 abort_req, B1413).
        const uint32_t en = FM(DMA_CONTROL, DMA_ENABLE), ab = FM(DMA_CONTROL, DMA_ABORT);
        if (((old & en) && !(dma_control_ & en)) || (!(old & ab) && (dma_control_ & ab))) disable_cause();
        break;
    }
    case FX1_CSI2_DMA_BUFFER0_ADDR: dma_buf0_ = merge(dma_buf0_, value, lanes, RWM(DMA_BUFFER0_ADDR)); break;
    case FX1_CSI2_DMA_BUFFER1_ADDR: dma_buf1_ = merge(dma_buf1_, value, lanes, RWM(DMA_BUFFER1_ADDR)); break;
    case FX1_CSI2_DMA_BUFFER_SIZE: dma_size_ = merge(dma_size_, value, lanes, RWM(DMA_BUFFER_SIZE)); break;
    case FX1_CSI2_DMA_ATTR: dma_attr_ = merge(dma_attr_, value, lanes, RWM(DMA_ATTR)); break;  // max_outstanding RO (G04)
    case FX1_CSI2_LINE_PITCH: line_pitch_ = merge(line_pitch_, value, lanes, RWM(LINE_PITCH)); break;
    case FX1_CSI2_META_AREA_SIZE: meta_area_size_ = merge(meta_area_size_, value, lanes, RWM(META_AREA_SIZE)); break;
    case FX1_CSI2_BUFFER_RELEASE:
        for (unsigned s = 0; s < 2; ++s) {
            const uint32_t bit = s ? FM(BUFFER_RELEASE, RELEASE_BUF1) : FM(BUFFER_RELEASE, RELEASE_BUF0);
            // release_buf pulse to the Buffer FSM (ST_SW_* -> ST_FREE at the next
            // sys_clk edge; BUFFER_OWNERSHIP may lag the write, B1411, M99-122).
            if ((lanes & value & bit) && buf_[s] != BufState::HwOwned) {
                sys_.buffer_release(s);
                release_ev_.notify(sc_core::SC_ZERO_TIME);
            }
        }
        break;
    case FX1_CSI2_TPG_CONTROL:
        tpg_control_ = merge(tpg_control_, value, lanes, RWM(TPG_CONTROL));
        warn_map_under_tpg();
        break;
    case FX1_CSI2_TPG_RESOLUTION: tpg_resolution_ = merge(tpg_resolution_, value, lanes, RWM(TPG_RESOLUTION)); break;
    case FX1_CSI2_TPG_BLANKING: tpg_blanking_ = merge(tpg_blanking_, value, lanes, RWM(TPG_BLANKING)); break;
    case FX1_CSI2_EMB_EXTRACT_CFG0: emb_cfg0_ = merge(emb_cfg0_, value, lanes, RWM(EMB_EXTRACT_CFG0)); break;
    case FX1_CSI2_EMB_EXTRACT_CFG1: emb_cfg1_ = merge(emb_cfg1_, value, lanes, RWM(EMB_EXTRACT_CFG1)); break;
    default: break;  // RO registers and reserved offsets: writes ignored (C01, D07)
    }
    update_sys_config();
    sys_wake_ev_.notify(sc_core::SC_ZERO_TIME);
    update_irq();
}

// ---------------------------------------------------------------- transport

void Csi2RxController::b_transport(tlm::tlm_generic_payload& tx, sc_core::sc_time& delay) {
    tx.set_dmi_allowed(false);  // registers have side effects
    if (!tx.is_read() && !tx.is_write()) {
        tx.set_response_status(tlm::TLM_COMMAND_ERROR_RESPONSE);
        return;
    }
    const uint64_t addr = tx.get_address();
    const unsigned len = tx.get_data_length();
    if (!tx.get_data_ptr() || len == 0 || tx.get_streaming_width() < len) {
        tx.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
        return;
    }
    if (tx.get_byte_enable_ptr() && tx.get_byte_enable_length() == 0) {
        tx.set_response_status(tlm::TLM_BYTE_ENABLE_ERROR_RESPONSE);
        return;
    }
    // A register access takes effect at its annotated time (same rule as the
    // FX1 DMA and ISP models); the returned delay carries the access latency.
    if (delay != sc_core::SC_ZERO_TIME) {
        if (sc_core::sc_get_current_process_handle().proc_kind() != sc_core::SC_THREAD_PROC_) {
            SC_REPORT_ERROR(name(), "CSR access with a non-zero annotated delay from a method process");
            tx.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
            return;
        }
        wait(delay);
        delay = sc_core::SC_ZERO_TIME;
    }
    if (addr >= FX1_CSI2_CSR_DECODED_BYTES || addr + len > FX1_CSI2_CSR_DECODED_BYTES) {
        tx.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);  // DECERR, no side effect (D07)
        return;
    }
    // SoC adapter (D42): a TLM access maps onto one AXI4-Lite beat only when it
    // is 1, 2 or 4 bytes inside one word; any other shape is refused with SLVERR
    // before any side effect (C04). This is the adapter's rule, not the IP's.
    const uint32_t lane0 = static_cast<uint32_t>(addr & 3);
    if ((len != 1 && len != 2 && len != 4) || lane0 + len > 4) {
        tx.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
        return;
    }
    const uint32_t word = static_cast<uint32_t>(addr & ~uint64_t(3));
    unsigned char* data = tx.get_data_ptr();
    if (tx.is_read()) {
        uint32_t v = 0;
        (void)axil_read(word, v);
        for (unsigned i = 0; i < len; ++i)
            if (byte_enabled(tx, i)) data[i] = static_cast<unsigned char>(v >> (8 * (lane0 + i)));
    } else {
        uint32_t v = 0;
        uint8_t strb = 0;
        for (unsigned i = 0; i < len; ++i)
            if (byte_enabled(tx, i)) {
                v |= uint32_t(data[i]) << (8 * (lane0 + i));
                strb = static_cast<uint8_t>(strb | (1u << (lane0 + i)));
            }
        resp_hold_ = sc_core::SC_ZERO_TIME;
        (void)axil_write(word, v, strb);
    }
    delay += cfg_.csr_latency + resp_hold_;
    resp_hold_ = sc_core::SC_ZERO_TIME;
    tx.set_response_status(tlm::TLM_OK_RESPONSE);
}

Csi2RxController::AxiResp Csi2RxController::axil_write(uint32_t addr, uint32_t wdata, uint8_t wstrb) {
    const uint32_t a = addr & 0xFFFu;  // ADDR_WIDTH 12 (B0227/R72)
    if (a >= FX1_CSI2_CSR_DECODED_BYTES) return AxiResp::DecErr;
    uint32_t lanes = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (wstrb >> i & 1) lanes |= 0xFFu << (8 * i);
    if (lanes && !in_reset_) csr_write(a & ~3u, wdata & lanes, lanes);  // register file held in reset
    return AxiResp::Okay;
}

Csi2RxController::AxiResp Csi2RxController::axil_read(uint32_t addr, uint32_t& rdata) {
    const uint32_t a = addr & 0xFFFu;
    rdata = 0;
    if (a >= FX1_CSI2_CSR_DECODED_BYTES) return AxiResp::DecErr;
    rdata = in_reset_ ? 0 : csr_read(a & ~3u, true);
    return AxiResp::Okay;
}

unsigned Csi2RxController::transport_dbg(tlm::tlm_generic_payload& tx) {
    // Side-effect-free reads only (C05).
    if (!tx.is_read() || !tx.get_data_ptr()) return 0;
    const uint64_t addr = tx.get_address();
    const unsigned len = tx.get_data_length();
    if (addr >= FX1_CSI2_CSR_DECODED_BYTES || (len != 1 && len != 2 && len != 4) || (addr & 3) + len > 4) return 0;
    const uint32_t v = csr_read(static_cast<uint32_t>(addr & ~uint64_t(3)), false);
    for (unsigned i = 0; i < len; ++i) tx.get_data_ptr()[i] = static_cast<unsigned char>(v >> (8 * ((addr & 3) + i)));
    tx.set_response_status(tlm::TLM_OK_RESPONSE);
    return len;
}

}  // namespace fx1::csi2
