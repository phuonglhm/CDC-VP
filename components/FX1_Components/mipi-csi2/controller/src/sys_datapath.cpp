#include "fx1_csi2/sys_datapath.h"

namespace fx1::csi2 {

SysDatapath::SysDatapath(SysParams p)
    : p_(p), lb_(p.line_buffer_depth, p.full_watermark), fb_(p.stream_fifo_depth, p.dma_fifo_depth), dma_(p.dma) {}

void SysDatapath::reset(bool full) {
    cdc_flush();
    pa_.reset();
    b2p_.reset();
    tpg_.reset();
    mux_.reset();
    lb_.reset();
    fb_.reset();
    axis_.reset();
    fc_.reset(full);
    ctl_.reset();
    dma_.reset(full);
    ecu_.reset(full);
    ecu_in_ = {};
    wc_unknown_ = false;
    release_req_ = {};
    ledger_.clear();
    stream_wait_.clear();
    discard_ = 3;
    stop_hold_ = false;
    lb_full_q_ = lb_ovf_q_ = false;
}

void SysDatapath::core_disable() {
    pa_.reset();
    cdc_flush();
    stop_hold_ = true;
    // The DMA path follows the dropped captures (bind_drop, Control FSM
    // dma_abort_req), MAS14 B1353/B1403; no direct abort here.
}

// VP observer only (direct CSI->ISP): one outcome per capture, the CSI's own
// view of it under IP 1.2.0 (MAS14 B1018/B1065, CSR14 RD!G123; migration D61
// as revised after the V8 review, F4). A capture is dropped only when Control
// FSM drops it (capture_dropped, including the stream skip that a DMA refusal
// causes with stream_follow_dma_drop = 1). A DMA refusal with follow = 0
// (dma_drop: Refused) leaves the stream untouched (B1065): the capture reports
// Ok; IRQ 14 / FRAME_DROP_COUNT and the DMA state still record the refusal. A
// DMA fault after the claim (AXI error, region overflow, dma_abort) is likewise
// not a stream outcome (D21). The outcome waits only for the claim decision,
// made one cycle after capture_start (it decides the follow = 1 skip), never
// for the end of the buffer.
void SysDatapath::resolve_ledger() {
    for (const auto& [id, out] : dma_.take_outcomes()) {
        if (out != DmaOutcome::Claimed && out != DmaOutcome::Refused && out != DmaOutcome::NotTaking) continue;
        for (auto& e : ledger_)
            if (e.id == id && e.dma && e.out == DmaOutcome::None) {
                e.out = out;
                break;
            }
    }
    // Per capture (V8 review F2): an entry whose own end and claim decision are
    // known reports now, whatever an older capture still waits for.
    for (auto it = ledger_.begin(); it != ledger_.end();) {
        const LedgerEntry& e = *it;
        if (!e.ended || (e.dma && e.out == DmaOutcome::None)) {
            ++it;
            continue;
        }
        const bool dropped = e.ctl_dropped;  // stream view only (D61 revised, V8 review F4)
        if (obs_)
            obs_->capture_end(e.seq, dropped ? CaptureOutcome::Dropped
                                     : e.missing_fe ? CaptureOutcome::MissingFe
                                                    : CaptureOutcome::Ok);
        it = ledger_.erase(it);
    }
}

bool SysDatapath::terminal_pending(uint64_t seq) const {
    for (const auto& e : ledger_)
        if (e.seq == seq) return true;
    return false;
}

// ---------------------------------------------------------------- CDC FIFO (C25)

void SysDatapath::cdc_flush() {
    cdc_.clear();
    cdc_dropping_ = cdc_marker_pending_ = false;
}

void SysDatapath::cdc_push(const MergedWord& w, uint64_t t_ps) {
    if (stop_hold_) return;  // C37: the FIFO is held flushed until the stop has completed
    // A burst that met a full FIFO is lost from that word to its end and is
    // replaced, at its position in the stream, by an abort marker.
    if (cdc_dropping_) {
        ++cdc_lost_;
        if (w.eob) {
            cdc_dropping_ = false;
            cdc_marker_pending_ = true;
        }
        return;
    }
    if (cdc_marker_pending_ && cdc_.size() < p_.cdc_depth) {
        MergedWord m;
        m.sob = m.eob = true;
        cdc_.push_back({m, t_ps, 0});
        cdc_marker_pending_ = false;
    }
    if (cdc_marker_pending_ || cdc_.size() >= p_.cdc_depth) {
        ++cdc_lost_;
        if (!cdc_marker_pending_ && sys_ev_) sys_ev_->sys_cdc_overflow();
        if (w.eob) cdc_marker_pending_ = true;
        else cdc_dropping_ = true;
        return;
    }
    cdc_.push_back({w, t_ps, 0});
    if (cdc_.size() > cdc_max_) cdc_max_ = static_cast<unsigned>(cdc_.size());
}

// ---------------------------------------------------------------- Packet Analyzer events

void SysDatapath::pa_beat(const PayloadBeat& b) {
    // discard_gate: the bit of force_discard of the packet's channel suppresses
    // bp_valid and emb_valid only.
    if (discard_ >> (b.vc & 1) & 1) return;
    if (b.embedded) {
        fc_.emb_beat(b);
    } else {
        bp_ = b;
        bp_valid_ = true;
        fc_.image_beat(b);
    }
    if (pa_ev_) pa_ev_->pa_beat(b);
}

void SysDatapath::pa_error(PaError e, int vc, unsigned line) {
    const uint8_t bit = vc >= 0 ? static_cast<uint8_t>(1u << (vc & 1)) : 0;
    switch (e) {
    case PaError::Ecc2: ctl_in_.err_ecc2 = true; break;
    case PaError::LaneAbort: ctl_in_.err_lane_abort = true; break;
    case PaError::Crc: ctl_in_.err_crc |= bit; break;
    case PaError::Wc:
        if (vc < 0) ctl_in_.err_wc_unknown = true;
        else ctl_in_.err_wc |= bit;
        break;
    default: break;  // ECC1, unsupported DT, frame sync / frame level: not drop causes
    }
    // ERROR_CAPTURE triggers (Table 6-61): frame sync (bits 1/3), CRC, ECC 2-bit,
    // WC, lane abort; frame-level errors, ECC 1-bit and unsupported DT are not.
    switch (e) {
    case PaError::FrameSync: ecu_in_.trg[ErrorCaptureUnit::kFrameSync] = true; break;
    case PaError::Crc: ecu_in_.trg[ErrorCaptureUnit::kCrc] = true; break;
    case PaError::Ecc2: ecu_in_.trg[ErrorCaptureUnit::kEcc2] = true; break;
    case PaError::Wc:
        ecu_in_.trg[ErrorCaptureUnit::kWc] = true;
        if (vc < 0) wc_unknown_ = true;
        break;
    case PaError::LaneAbort: ecu_in_.trg[ErrorCaptureUnit::kLaneAbort] = true; break;
    default: break;
    }
    if (vc >= 0 && (e == PaError::FrameSync || e == PaError::Crc || e == PaError::Wc)) ecu_in_.err_vc = static_cast<unsigned>(vc & 1);
    if (pa_ev_) pa_ev_->pa_error(e, vc, line);
}

void SysDatapath::pa_packet_done() {
    if (pa_ev_) pa_ev_->pa_packet_done();
}

void SysDatapath::pa_frame_start(unsigned vc, uint16_t n) {
    fc_fs_ = true;
    fc_vc_ = static_cast<uint8_t>(vc);
    if (!mux_.active_sel()) fc_.frame_start(vc, n);  // Event Source Select
    if (pa_ev_) pa_ev_->pa_frame_start(vc, n);
}

void SysDatapath::pa_frame_end(unsigned vc, uint16_t n) {
    fc_fe_ = true;
    fc_vc_ = static_cast<uint8_t>(vc);
    if (!mux_.active_sel()) fc_.frame_end(vc);
    if (pa_ev_) pa_ev_->pa_frame_end(vc, n);
}

void SysDatapath::pa_gsp(uint8_t vc, uint8_t dt, uint16_t data) {
    if (pa_ev_) pa_ev_->pa_gsp(vc, dt, data);
}

void SysDatapath::pa_null_blank() {
    if (pa_ev_) pa_ev_->pa_null_blank();
}

void SysDatapath::pa_vc_unsupported() {
    if (pa_ev_) pa_ev_->pa_vc_unsupported();
}

// ---------------------------------------------------------------- one sys_clk edge

void SysDatapath::cycle(const SysConfig& cfg, uint64_t now_ps, uint64_t now_ns) {
    ++cycles_;
    cfg_ = &cfg;
    for (auto& e : cdc_)
        if (e.t_ps < now_ps && e.edges < 255) ++e.edges;
    if (cdc_marker_pending_ && !cdc_dropping_ && cdc_.size() < p_.cdc_depth) {
        MergedWord m;
        m.sob = m.eob = true;
        cdc_.push_back({m, now_ps, 0});
        cdc_marker_pending_ = false;
    }

    // Registered state at the start of the cycle. A latched stop (C37) holds
    // core_enable low for the blocks of this domain until it has completed.
    const bool core_en = cfg.core_enable && !stop_hold_;
    if (stop_hold_) cdc_flush();
    const bool active_sel = mux_.active_sel();
    const CtlOut co = ctl_.outputs(active_sel, CtlCfg{cfg.fc.vc_exposure_map, cfg.fc.tpg_dual_vc_en});
    discard_ = co.force_discard;

    // Downstream handshakes, from the consumers back to Line Buffer.
    const bool tready = axis_sink_ ? axis_sink_->axis_cycle(axis_.tvalid(), axis_.beat()) : true;
    const bool fbs_valid = fb_.stream_valid();
    const OutBeat fbs = fbs_valid ? fb_.stream_head() : OutBeat{};
    const bool fbs_take = fbs_valid && axis_.fbs_ready();
    const bool fbd_valid = fb_.dma_valid();
    const OutBeat fbd = fbd_valid ? fb_.dma_head() : OutBeat{};
    // DMA (Block 13): Frame Binder on the registered events of the previous
    // cycle and the ctx_slot / ctx_orphan registers, completion tokens; then
    // the fbd beat (Pixel Writer) and the metadata word (Metadata Writer).
    if (co.dma_abort_req) dma_.abort_req();  // first cycle of ST_HOLD
    {
        DmaFcIn regs;
        for (unsigned x = 0; x < 2; ++x) {
            regs.ctx_slot[x] = static_cast<uint8_t>(fc_.channel_slot(x));
            regs.ctx_orphan[x] = fc_.orphan(x);
        }
        dma_.begin_cycle(cfg.dma, active_sel, tpg_.height_shadow(), regs);
    }
    const bool fbd_ready = dma_.fbd_ready(fbd_valid, fbd);
    if (fbd_valid && fbd_ready) dma_.beat(fbd);
    const bool fb_ready = fb_.ready(cfg.fb);
    const bool lb_take = lb_.out_valid() && fb_ready;
    const PxBeat lb_head = lb_.out();

    // Pixel sources and TPG Mux (combinational).
    const PxBeat rx_px = b2p_.out();
    TpgMux::In mi;
    mi.rx = &rx_px;
    mi.tpg_valid = tpg_.px_valid();
    if (mi.tpg_valid) mi.tpg = tpg_.px();
    mi.lb_full = lb_.full();
    mi.lb_empty = lb_.empty();
    mi.tpg_enable = cfg.tpg.enable;
    mi.rx_ctx_clear = co.rx_ctx_clear;
    const bool tpg_ready = mux_.tpg_ready(mi);
    PxBeat wr;
    const bool wr_valid = mux_.output(mi, wr);

    // Packet Analyzer: at most one word of the asynchronous FIFO per cycle.
    FcConfig fcc = cfg.fc;
    fcc.core_enable = core_en;
    fcc.active_sel = active_sel;  // Event Source Select is done inside Frame Context (Table 6-41)
    fc_.begin_cycle(fcc, now_ns, co.capture_drop, co.drop_vc_mask);
    ctl_in_ = CtlIn{};
    ecu_in_ = {};
    wc_unknown_ = false;
    // Metadata stream towards the DMA: the head word of the staging FIFO.
    const bool meta_take = fc_.meta_valid() && dma_.meta_ready();
    const bool dma_drop_now = dma_.take_dma_drop();  // decided by the Frame Binder of this cycle
    if (meta_take) dma_.meta_word(fc_.meta_head());
    bp_valid_ = false;
    fc_fs_ = fc_fe_ = false;
    if (core_en && !cdc_.empty() && cdc_.front().edges >= p_.cdc_latency_cycles) {
        const MergedWord w = cdc_.front().w;
        cdc_.pop_front();
        pa_.push(w, cfg.pa, *this);
    }
    const TestPatternGenerator::Events tev = tpg_.clock(cfg.tpg, core_en, tpg_ready, mi.lb_empty);
    if (active_sel) {
        if (tev.fs) fc_.frame_start(tev.fvc, 0);  // tpg_fs / tpg_fe of the VC tpg_fvc (B0592)
        if (tev.fe) fc_.frame_end(tev.fvc);
    }
    // Error Capture Unit: cur_frame_id is the registered value of the cycle
    // (B0923); cur_line is taken after this cycle's bp_eol, because the VP
    // reports a CRC error in the cycle of its bp_eol (migration A9, MAS: the
    // cycle after), so the line count matches MAS's "1-based failing line".
    if (wc_unknown_) {
        // D10: a truncated header has no channel; it is recorded as unknown
        // (one packet per cycle, so no known-channel WC shares the cycle).
        ecu_in_.trg[ErrorCaptureUnit::kWc] = false;
        ecu_in_.trg[ErrorCaptureUnit::kLaneAbort] = true;
    }
    for (unsigned vc = 0; vc < 2; ++vc) {
        ecu_in_.cur_frame_id[vc] = fc_.cur_frame_id(vc);
        ecu_in_.cur_line[vc] = fc_.cur_line(vc);
    }
    if (evt_block_ && evt_block_()) ecu_in_.trg = {};  // triggers are gated events (err_*_g, B1137)
    if (ecu_.clock(ecu_in_) && sys_ev_) sys_ev_->sys_error_capture(ecu_.error_capture());
    const FcCycleOut fo = fc_.end_cycle(meta_take);

    // Register updates.
    axis_.clock(tready, fbs_valid, fbs, co.asm_abort_req, co.asm_abort_mask, cfg.fb.axis_enable, co.asm_skip_req,
                co.asm_skip_mask, cfg.fc.vc_exposure_map);
    bool fb_ovf = false;
    if (co.fb_flush) fb_.reset();
    else fb_ovf = fb_.clock(cfg.fb, lb_take ? &lb_head : nullptr, fbs_take, fbd_valid && fbd_ready);
    bool lb_ovf = false;
    // M18: the entry carries the frame id of its capture (after this cycle's frame events).
    if (wr_valid) {
        wr.tag = fc_.frame_id_now(wr.vc & 1u);
        wr.seq = fc_.cur_capture_seq(wr.vc & 1u);  // VP observer sideband
    }
    if (co.lb_flush) lb_.reset();
    else lb_ovf = lb_.clock(wr_valid ? &wr : nullptr, fb_ready);
    b2p_.clock(bp_valid_ ? &bp_ : nullptr);
    mi.fc_fs = fc_fs_;
    mi.fc_fe = fc_fe_;
    mi.fc_vc = fc_vc_;
    mi.tpg_fs = tev.fs;
    mi.tpg_eof = tev.eof;
    mux_.clock(mi);

    ctl_in_.lb_full = mi.lb_full;
    ctl_in_.lb_overflow = lb_ovf;
    ctl_in_.fb_overflow = fb_ovf;
    ctl_in_.core_enable = core_en;
    ctl_in_.axis_enable = cfg.fb.axis_enable;
    ctl_in_.active_sel = active_sel;
    ctl_in_.capture_start = fo.capture_start;
    ctl_in_.capture_end = fo.capture_end;
    ctl_in_.capture_dropped = fo.capture_dropped;
    ctl_in_.ev_fs = fo.ev_fs;
    ctl_in_.ev_vc = fo.ev_vc;
    ctl_in_.lead_vc = fc_.lead_vc();
    ctl_in_.dma_drop = dma_drop_now;  // Frame Binder: one cycle after capture_start (B1347)
    ctl_in_.follow_dma_drop = cfg.fb.follow_dma_drop;
    const bool frame_drop_pulse = ctl_.clock(ctl_in_);  // IRQ 14 / FRAME_DROP_COUNT (B1018, migration D02)
    // DMA claim and capture boundaries, ends before starts (a sync close and the
    // next lead Frame Start share a cycle).
    for (unsigned s = 0; s < 2; ++s)
        if (fo.capture_end[s]) {
            const uint64_t seq = fc_.slot_seq(s);
            for (auto& e : ledger_)
                if (e.seq == seq && !e.ended) {
                    e.ended = true;
                    e.ctl_dropped = fo.capture_dropped[s];
                    e.missing_fe = fo.capture_missing_fe[s];
                }
            if (obs_) stream_wait_.push_back(fc_.slot_seq(s));
        }
    for (unsigned s = 0; s < 2; ++s)
        if (fo.capture_start[s]) {
            LedgerEntry e;
            e.id = fc_.slot_frame_id(s);
            e.seq = fc_.slot_seq(s);
            e.dma = true;  // resolved by the DMA outcome (NotTaking when the path did not take part)
            ledger_.push_back(e);
        }
    {
        DmaFcIn now;
        now.capture_start = fo.capture_start;
        now.capture_end = fo.capture_end;
        now.capture_dropped = fo.capture_dropped;
        now.ev_fs = fo.ev_fs;
        now.ev_vc = fo.ev_vc;
        now.lead_vc = fc_.lead_vc();
        for (unsigned s = 0; s < 2; ++s) now.slot_frame_id[s] = fc_.slot_frame_id(s);
        dma_.end_cycle(now, release_req_);
        release_req_ = {};
    }
    if (obs_)
        for (unsigned s = 0; s < 2; ++s)
            if (fo.capture_start[s]) obs_->capture_start(fc_.slot_seq(s), fc_.slot_frame_id(s), fc_.slot_timestamp(s), epoch_);
    resolve_ledger();
    observe_stream_ends();
    // The stop has completed once every capture has ended (as dropped), the
    // drop sequence has brought Control FSM to ST_IDLE and the stream master
    // has finished the abort it requested (its last abort beat accepted, or
    // nothing to terminate): Finalize Sequencer back in PASSTHROUGH. A stop
    // that issued no abort finds it there already.
    if (stop_hold_ && ctl_.state() == ControlFsm::State::Idle && !fc_.slot_open(0) && !fc_.slot_open(1) &&
        axis_.state() == AxisMaster::State::Passthrough)
        stop_hold_ = false;

    // Events towards the register file.
    if (!sys_ev_) return;
    for (unsigned s = 0; s < 2; ++s)
        if (fo.capture_end[s]) sys_ev_->sys_capture_end(fc_.slot_frame_id(s), fo.capture_done, fo.done_timestamp);
    if (frame_drop_pulse) sys_ev_->sys_frame_dropped();
    if (fo.meta_overflow) sys_ev_->sys_meta_overflow();
    const bool lbf = mi.lb_full && !active_sel;
    if (lbf && !lb_full_q_) sys_ev_->sys_line_buffer_full();
    lb_full_q_ = lbf;
    // D19 (RD!G121, B0754): every refused write is a new loss event, not only the first of a run.
    if (lb_ovf) sys_ev_->sys_line_buffer_overflow();
    lb_ovf_q_ = lb_ovf;
    if (fb_ovf) sys_ev_->sys_fmtbridge_overflow();
    if (b2p_.out().count && b2p_.out().err_wc_align) sys_ev_->sys_err_wc_align();
    for (unsigned vc = 0; vc < 2; ++vc) {
        if (fo.err_frame_num[vc]) sys_ev_->sys_frame_num_err(vc);
        if (fo.published[vc]) sys_ev_->sys_published(vc, fc_.published(vc));
        if (fo.err_resolution[vc]) sys_ev_->sys_resolution_mismatch(vc);
    }
}

// VP observer: an ended capture can still put a beat on the stream while one
// of its beats is in the Line Buffer, the Format Bridge stream side or the
// master registers, or while a drop / stop sequence is on its way to an abort
// beat that would carry it (the master's last accepted beat; D2a review F1).
bool SysDatapath::stream_resident(uint64_t seq) const {
    if (lb_.holds(seq) || fb_.stream_holds(seq) || axis_.holds(seq)) return true;
    const bool abort_ahead = ctl_.abort_pending() || axis_.state() != AxisMaster::State::Passthrough;
    return abort_ahead && axis_.last_seq() == seq;
}

// Its stream boundary once it is not resident; per capture, not behind an older
// capture still held (D2a review F2): what stays is resident, hence bounded.
// After the boundary the master no longer attributes an abort to it.
void SysDatapath::observe_stream_ends() {
    for (auto it = stream_wait_.begin(); it != stream_wait_.end();) {
        const uint64_t seq = *it;
        if (stream_resident(seq) || terminal_pending(seq)) {  // terminal first (V8 review F2)
            ++it;
            continue;
        }
        it = stream_wait_.erase(it);
        axis_.release_seq(seq);
        obs_->capture_stream_end(seq);
    }
}

bool SysDatapath::quiescent(const SysConfig& cfg) const {
    if (stop_hold_ || !dma_.quiescent() || !stream_wait_.empty() || release_req_[0] || release_req_[1]) return false;
    return cdc_.empty() && !cdc_marker_pending_ && b2p_.quiescent() && tpg_.quiescent(cfg.tpg, cfg.core_enable) &&
           mux_.quiescent(cfg.tpg.enable, lb_.empty()) && lb_.empty() && fb_.quiescent() && axis_.quiescent() &&
           fc_.quiescent() && ctl_.quiescent(cfg.core_enable, cfg.fb.axis_enable) && !lb_full_q_ && !lb_ovf_q_;
}

}  // namespace fx1::csi2
