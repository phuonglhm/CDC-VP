// DMA of the CSI-2 RX (MAS14 Block No. 13). See dma_engine.h. Locators:
// Frame Binder B1347-B1357, Pixel Writer B1359-B1374, Metadata Writer
// B1376-B1379, Buffer Manager B1381-B1385 / Tables 6-75, 6-76, AXI Engine
// B1387-B1388; migration decisions D03 (dma_drop), D30 (soft_reset and queued
// commands), D31 (last_buf), D32 (low bits masked at the claim), Q5 (record
// split at the burst / 4 KB limits).
#include "fx1_csi2/dma_engine.h"

#include <algorithm>

namespace fx1::csi2 {

namespace {
unsigned popcount8(uint8_t v) {
    unsigned n = 0;
    for (; v; v &= static_cast<uint8_t>(v - 1)) ++n;
    return n;
}
constexpr uint64_t k4K = 4096;
constexpr unsigned kRecordBeats = (FrameContext::kRecordWords + 1) / 2;  // ceil(RECORD_WORDS / 2)
}  // namespace

DmaEngine::DmaEngine(DmaParams p, DmaEvents* ev, uint32_t epoch) : p_(p), ev_(ev), epoch_(epoch) {}

// ---------------------------------------------------------------- reset

void DmaEngine::reset(bool full) {
    ++epoch_;
    if (full) {
        // resetn / full_reset: every state, the AXI Engine included; the writes
        // in flight are abandoned together with the interconnect (B1328).
        const uint32_t ae = axi_epoch_ + 1;
        const bool was_busy = busy_;
        *this = DmaEngine(p_, ev_, epoch_);
        axi_epoch_ = ae;
        if (was_busy && ev_) ev_->dma_busy(false);  // the register side follows the reset
        return;
    }
    // soft_reset (B1327, D30): buffers being written or drained are aborted and
    // return to ST_FREE once their writes in flight are back; every binding to
    // discard; software-owned buffers kept; command FIFOs and AXI Engine untouched.
    for (unsigned b = 0; b < 2; ++b) {
        if (st_[b] == Fsm::Write) leave_write(b);
        if (st_[b] == Fsm::Write || st_[b] == Fsm::Drain) st_[b] = Fsm::Abort;
        if (st_[b] == Fsm::Abort) soft_seen_[b] = true;
    }
    pending_ = meta_pending_ = active_ = meta_active_ = {};
    fresh_ = meta_fresh_ = pend_load_ = sof_seen_ = meta_sof_seen_ = {};
    cap_start_q_ = {};
    ev_fs_q_ = false;
    slot_ok_ = {};
    if (raw_.beats) raw_push(true);  // its beats are released by a SKIP
    if (pay_.beats) meta_pay_push(true);
    rec_n_ = 0;
    rec_buf_ = -1;
    line_idx_ = {};
    line_bytes_ = 0;
    abort_req_ = abort_all_now_ = dma_drop_out_ = false;
    update_busy();
}

// ---------------------------------------------------------------- Frame Binder

int DmaEngine::pick() const {
    const unsigned other = (last_buf_ + 1) & 1;
    if (st_[other] == Fsm::Free) return static_cast<int>(other);
    if (st_[last_buf_] == Fsm::Free) return static_cast<int>(last_buf_);
    return -1;
}

void DmaEngine::claim(unsigned b, uint8_t lead_vc, uint16_t frame_id) {
    Shadow& s = sh_[b];
    s.base = cfg_.base[b] & ~7u;  // bits 2:0 cleared at the claim (B1381, D32)
    s.raw = cfg_.size & ~7u;
    s.meta = cfg_.meta_area_size & ~7u;
    s.bpl = cfg_.bytes_per_line;
    s.stride = (uint32_t(cfg_.bytes_per_line) + cfg_.line_padding) & ~7u;
    s.max_beats = std::min<unsigned>(unsigned(cfg_.max_burst_len) + 1, p_.max_burst_beats);
    s.qos = cfg_.qos;
    s.prot = cfg_.prot;
    s.policy = cfg_.err_policy_release;
    s.tpg = active_sel_;
    s.tpg_height = tpg_height_;
    st_[b] = Fsm::Write;
    ended_[b] = bind_drop_[b] = wr_err_[b] = axi_err_[b] = soft_seen_[b] = lv_stop_[b] = false;
    joined_[b] = rec_seen_[b] = moved_[b] = lv_any_[b] = {};
    lines_[b] = rec_lines_[b] = lv_line_[b] = {};
    joined_[b][lead_vc & 1] = true;
    buf_fid_[b] = frame_id;
    last_buf_ = b;  // D31: the buffer most recently claimed
    last_lv_reported_[b] = 0xFFFF;
    if (ev_) {
        ev_->dma_set_buffer(b, BufState::HwOwned, frame_id);  // FRAME_ID at dma_buf_claim
        ev_->dma_set_active_buffer(b);
        ev_->dma_set_last_valid_line(b, 0xFFFF);  // 0xFFFF at the claim (B1384)
    }
}

void DmaEngine::binder(const DmaFcIn& regs) {
    const bool run = cfg_.enable && cfg_.start && !cfg_.abort;
    bool claimed = false;
    uint8_t claimed_buf = 0;
    for (unsigned s = 0; s < 2; ++s) {
        if (!cap_start_q_[s]) continue;
        const int p = pick();
        if (run && p >= 0) {
            claim(static_cast<unsigned>(p), lead_vc_q_, cap_fid_q_[s]);
            outcomes_.push_back({cap_fid_q_[s], DmaOutcome::Claimed});
            slot_ok_[s] = true;
            slot_buf_[s] = static_cast<uint8_t>(p);
            claimed = true;
            claimed_buf = static_cast<uint8_t>(p);
        } else {
            slot_ok_[s] = false;
            if (run) {
                dma_drop_out_ = true;  // no free buffer (D03)
                outcomes_.push_back({cap_fid_q_[s], DmaOutcome::Refused});
            } else {
                outcomes_.push_back({cap_fid_q_[s], DmaOutcome::NotTaking});
            }
        }
    }
    // Pending binding update (B1355): abort_all has priority over the load (B1404).
    for (unsigned x = 0; x < 2; ++x) {
        const bool load = ev_fs_q_ && (ev_vc_q_ & 1u) == x;
        pend_load_[x] = load && !abort_all_now_;
        if (abort_all_now_) {
            pending_[x] = meta_pending_[x] = Binding{};
            continue;
        }
        if (!load) continue;
        Binding v;
        if ((lead_vc_q_ & 1u) == x) {
            if (claimed) v = {true, claimed_buf};
        } else {
            const unsigned s = regs.ctx_slot[x] & 1u;
            if (!regs.ctx_orphan[x] && slot_ok_[s]) {
                v = {true, slot_buf_[s]};
                joined_[v.buf][x] = true;  // bind_join
            }
        }
        pending_[x] = meta_pending_[x] = v;
    }
}

// ---------------------------------------------------------------- cycle

void DmaEngine::begin_cycle(const DmaConfig& cfg, bool active_sel, uint16_t tpg_height, const DmaFcIn& fc_regs) {
    cfg_ = cfg;
    active_sel_ = active_sel;
    tpg_height_ = tpg_height;
    // Completion tokens read from the completion FIFO (B1383 inflight, B1384).
    while (!cpl_.empty()) {
        const auto t = cpl_.front();
        cpl_.pop_front();
        token(t.first, t.second);
    }
    abort_all_now_ = abort_req_ || cfg_.abort;  // abort_all = dma_abort_req || dma_abort
    abort_req_ = false;
    binder(fc_regs);
    sof_seen_ = meta_sof_seen_ = {};
}

bool DmaEngine::fbd_ready(bool valid, const OutBeat& b) const {
    if (!valid) return true;
    const unsigned x = b.vc & 1u;
    const Binding nb = b.sof ? (fresh_[x] ? pending_[x] : Binding{}) : active_[x];
    const bool bind_tpg = nb.valid && writing(nb.buf) && sh_[nb.buf].tpg;
    const bool raw_full = raw_beats_ >= p_.raw_fifo_beats || raw_cmds_.size() >= p_.cmd_fifo;
    return bind_tpg ? !raw_full : true;
}

void DmaEngine::beat(const OutBeat& in) {
    const unsigned x = in.vc & 1u;
    // Binding tracker (B1366).
    const Binding nb = in.sof ? (fresh_[x] ? pending_[x] : Binding{}) : active_[x];
    const Binding prev = active_[x];
    if (in.sof) {
        sof_seen_[x] = true;
        if (prev.valid) moved_[prev.buf][x] = true;  // sof_evt with prev_valid (B1383 moved)
    }
    const Binding cur{nb.valid && writing(nb.buf), nb.buf};
    const uint16_t lidx = in.sof ? 0 : line_idx_[x];
    active_[x] = cur;
    line_idx_[x] = static_cast<uint16_t>(lidx + (in.eol ? 1 : 0));
    // Line address and clip (B1369).
    const uint32_t lb_prev = in.sol ? 0 : line_bytes_;
    const uint32_t lb = lb_prev + popcount8(in.keep);
    line_bytes_ = lb;
    if (!cur.valid) return;  // bound to discard: taken and dropped
    const Shadow& s = sh_[cur.buf];
    const uint64_t line_addr = s.base + uint64_t(x) * s.raw + uint64_t(lidx) * s.stride;
    const uint64_t beat_addr = line_addr + lb_prev;
    // AXI_ADDR_WIDTH = 32: a beat that would pass 4 GiB is clipped like a region
    // overflow (migration D57).
    const bool clip = lb > s.bpl || line_addr + lb > s.base + uint64_t(x + 1) * s.raw || line_addr + lb > (1ull << 32);
    const bool raw_full = raw_beats_ >= p_.raw_fifo_beats || raw_cmds_.size() >= p_.cmd_fifo;
    const bool lose = !s.tpg && raw_full;
    if (clip || lose) {
        // Not written; the buffer is aborted, dma_buffer_overflow (B1360, B1372).
        wr_err_[cur.buf] = true;
        if (ev_) ev_->dma_overflow(epoch_);
        return;
    }
    // Burst & command builder (B1374), store-and-forward.
    if (raw_.beats == 0) {
        raw_ = Open{};
        raw_.addr = beat_addr;
        raw_.vc = static_cast<uint8_t>(x);
        raw_.buf = cur.buf;
        raw_.bound = true;
        raw_.line = lidx;
    }
    for (unsigned i = 0; i < 8; ++i) {
        raw_.data.push_back(static_cast<uint8_t>(in.data >> (8 * i)));
        raw_.strb.push_back((in.keep >> i & 1) ? 0xFF : 0x00);
    }
    ++raw_.beats;
    ++raw_beats_;
    max_raw_beats_ = std::max(max_raw_beats_, raw_beats_);
    const unsigned to_4k = static_cast<unsigned>((k4K - (raw_.addr & (k4K - 1))) >> 3);
    if (in.eol || raw_.beats == to_4k || raw_.beats == s.max_beats) {
        raw_.eol = in.eol;
        raw_push(false);
    }
}

// Closes the open RAW burst: a WRITE (wr_issue, eol_evt) or a SKIP.
void DmaEngine::raw_push(bool skip) {
    DmaCmd c;
    c.skip = skip;
    c.meta = false;
    c.buf = raw_.buf;
    c.addr = raw_.addr;
    c.beats = raw_.beats;
    c.data = std::move(raw_.data);
    c.strb = std::move(raw_.strb);
    c.qos = sh_[raw_.buf].qos;
    c.prot = sh_[raw_.buf].prot;
    c.vc = raw_.vc;
    c.line = raw_.line;
    c.eol = raw_.eol && !skip;
    c.epoch = axi_epoch_;
    if (!skip) {
        ++inflight_[c.buf];                 // wr_issue: in flight from the push (B1383)
        if (c.eol) ++lines_[c.buf][c.vc];   // eol_evt
    }
    raw_cmds_.push_back(std::move(c));
    raw_ = Open{};
}

// ---------------------------------------------------------------- Metadata Writer

bool DmaEngine::meta_ready() const {
    // Room for one more word and for everything that word can push in the
    // model's single cycle: a record's last word closes the open payload burst
    // (pay_cut, one command) and pushes the whole record split at the burst
    // limit and at a 4 KB boundary (Q5); a payload word pushes at most one
    // burst. The command reservation follows the actual split (V8 review F3,
    // D72 revised): with a 1-beat limit a record is five commands, so the
    // command FIFO never holds more than CMD_FIFO_DEPTH.
    // The data FIFO holds the queued bursts and the beats of the open payload
    // burst (written word by word, its command pushed when it closes).
    return meta_fifo_used() + kRecordBeats + 1 <= p_.meta_fifo_beats &&
           meta_cmds_.size() + record_cmds_worst() + 1 <= p_.cmd_fifo;
}

unsigned DmaEngine::record_cmds_worst() const {
    // Commands of one record in the worst case over both buffers: ceil(beats /
    // burst limit), plus one 4 KB cut (a 40-byte record crosses at most one
    // boundary); never more than one command per beat.
    const unsigned mb = std::min(max_meta_beats(0), max_meta_beats(1));
    return std::min(kRecordBeats, (kRecordBeats + mb - 1) / mb + 1);
}

unsigned DmaEngine::max_meta_beats(unsigned b) const {
    return std::max(1u, std::min<unsigned>(sh_[b].max_beats, p_.meta_max_burst_beats));
}

void DmaEngine::meta_word(const MetaWord& w) {
    meta_word_body(w);
    note_meta_fifos();
}

void DmaEngine::note_meta_fifos() {
    max_meta_cmds_ = std::max<unsigned>(max_meta_cmds_, static_cast<unsigned>(meta_cmds_.size()));
    max_meta_beats_ = std::max(max_meta_beats_, meta_fifo_used());
}

void DmaEngine::meta_word_body(const MetaWord& w) {
    if (w.kind) {
        meta_payload(w);
        return;
    }
    // Record Assembler (B1376).
    if (rec_n_ < kRecordWords) {
        rec_words_[rec_n_] = w.data;
        rec_be_[rec_n_] = w.byte_en;
    }
    if (rec_n_ == 0) rec_vc_ = w.vc & 1u;
    if (rec_n_ == 1) {
        const uint16_t fid = static_cast<uint16_t>(w.data & 0x3FFFu);
        rec_buf_ = (fid == buf_fid_[0] && writing(0)) ? 0 : (fid == buf_fid_[1] && writing(1)) ? 1 : -1;
    }
    ++rec_n_;
    if (w.last) {
        // A complete record: an open payload burst is closed first (pay_cut).
        if (pay_.beats) meta_pay_push(!(meta_active_[pay_.vc].valid && writing(pay_.buf)));
        meta_record_push();
        rec_n_ = 0;
        rec_buf_ = -1;
    }
}

void DmaEngine::meta_record_push() {
    if (rec_buf_ < 0 || rec_n_ != kRecordWords) return;  // matching no buffer in ST_WRITE: discarded
    const unsigned b = static_cast<unsigned>(rec_buf_), x = rec_vc_;
    if (!writing(b)) return;
    const Shadow& s = sh_[b];
    const uint64_t base = s.base + 2 * s.raw + uint64_t(x) * s.meta;
    if (uint64_t(kRecordWords) * 4 > s.meta || base + uint64_t(kRecordWords) * 4 > (1ull << 32)) {
        // A record word that would pass the end of the area: abort, overflow (B1377).
        wr_err_[b] = true;
        if (ev_) ev_->dma_overflow(epoch_);
        return;
    }
    // Two words per beat, the half of a missing word cleared (B1378); the
    // record split at the burst limit and at a 4 KB boundary (Q5).
    std::vector<uint8_t> data(kRecordBeats * 8, 0), strb(kRecordBeats * 8, 0);
    for (unsigned i = 0; i < kRecordWords; ++i)
        for (unsigned k = 0; k < 4; ++k) {
            data[i * 4 + k] = static_cast<uint8_t>(rec_words_[i] >> (8 * k));
            strb[i * 4 + k] = (rec_be_[i] >> k & 1) ? 0xFF : 0x00;
        }
    const unsigned max_beats = max_meta_beats(b);
    unsigned done = 0;
    while (done < kRecordBeats) {
        const uint64_t a = base + uint64_t(done) * 8;
        const unsigned to_4k = static_cast<unsigned>((k4K - (a & (k4K - 1))) >> 3);
        const unsigned n = std::min({kRecordBeats - done, to_4k, max_beats});
        DmaCmd c;
        c.meta = true;
        c.buf = static_cast<uint8_t>(b);
        c.addr = a;
        c.beats = n;
        c.data.assign(data.begin() + done * 8, data.begin() + (done + n) * 8);
        c.strb.assign(strb.begin() + done * 8, strb.begin() + (done + n) * 8);
        c.qos = s.qos;
        c.prot = s.prot;
        c.vc = static_cast<uint8_t>(x);
        c.epoch = axi_epoch_;
        ++inflight_[b];
        meta_beats_ += n;
        meta_cmds_.push_back(std::move(c));
        done += n;
    }
    // rec_done with the last command: the channel's record is written; its
    // line_count is the expected line count (B1376).
    rec_seen_[b][x] = true;
    rec_lines_[b][x] = static_cast<uint16_t>(rec_words_[5] >> 16);
    ++rec_written_;
}

void DmaEngine::meta_payload(const MetaWord& w) {
    const unsigned x = w.vc & 1u;
    if (w.sof) {
        meta_sof_seen_[x] = true;
        const Binding nb = meta_fresh_[x] ? meta_pending_[x] : Binding{};
        meta_active_[x] = {nb.valid && writing(nb.buf), nb.buf};
        if (meta_active_[x].valid) {
            const Shadow& s = sh_[nb.buf];
            pay_ptr_[x] = s.base + 2 * s.raw + uint64_t(x) * s.meta + 0x80;
        }
    }
    const Binding cur = meta_active_[x];
    if (!cur.valid || !writing(cur.buf)) return;  // bound to discard
    const Shadow& s = sh_[cur.buf];
    const uint64_t end = std::min<uint64_t>(s.base + 2 * s.raw + uint64_t(x + 1) * s.meta, 1ull << 32);
    if (pay_ptr_[x] + 4 > end) {
        wr_err_[cur.buf] = true;  // payload passing the end of the area (B1377)
        if (ev_) ev_->dma_overflow(epoch_);
        meta_active_[x] = Binding{};
        return;
    }
    const uint64_t beat_addr = pay_ptr_[x] & ~uint64_t(7);
    const unsigned half = static_cast<unsigned>((pay_ptr_[x] >> 2) & 1);
    const bool same_beat = pay_.beats && pay_.vc == x && pay_.buf == cur.buf && half == 1 &&
                           pay_.addr + uint64_t(pay_.beats - 1) * 8 == beat_addr;
    if (pay_.beats && !same_beat &&
        (pay_.vc != x || pay_.buf != cur.buf || pay_.addr + uint64_t(pay_.beats) * 8 != beat_addr))
        meta_pay_push(false);  // not contiguous: close the open burst first
    if (!same_beat) {
        if (pay_.beats == 0) {
            pay_ = Open{};
            pay_.addr = beat_addr;
            pay_.vc = static_cast<uint8_t>(x);
            pay_.buf = cur.buf;
            pay_.bound = true;
        }
        pay_.data.resize(pay_.data.size() + 8, 0);
        pay_.strb.resize(pay_.strb.size() + 8, 0);
        ++pay_.beats;
    }
    const size_t off = size_t(pay_.beats - 1) * 8 + half * 4;
    for (unsigned k = 0; k < 4; ++k) {
        pay_.data[off + k] = static_cast<uint8_t>(w.data >> (8 * k));
        pay_.strb[off + k] = (w.byte_en >> k & 1) ? 0xFF : 0x00;
    }
    pay_ptr_[x] += 4;
    const bool beat_full = (pay_ptr_[x] & 7) == 0;
    const uint64_t next = pay_.addr + uint64_t(pay_.beats) * 8;
    // Closed at meta_last, at the burst limit and at a 4 KB boundary (B1378).
    if (w.last || (beat_full && ((next & (k4K - 1)) == 0 || pay_.beats >= max_meta_beats(cur.buf)))) meta_pay_push(false);
}

void DmaEngine::meta_pay_push(bool skip) {
    DmaCmd c;
    c.skip = skip;
    c.meta = true;
    c.buf = pay_.buf;
    c.addr = pay_.addr;
    c.beats = pay_.beats;
    c.data = std::move(pay_.data);
    c.strb = std::move(pay_.strb);
    c.qos = sh_[pay_.buf].qos;
    c.prot = sh_[pay_.buf].prot;
    c.vc = pay_.vc;
    c.epoch = axi_epoch_;
    if (!skip) ++inflight_[c.buf];
    meta_beats_ += c.beats;
    meta_cmds_.push_back(std::move(c));
    pay_ = Open{};
}

// ---------------------------------------------------------------- Buffer Manager

void DmaEngine::leave_write(unsigned b) {
    // Every binding to the buffer, pending or active, in both writers, to discard (B1359).
    for (unsigned x = 0; x < 2; ++x) {
        if (pending_[x].valid && pending_[x].buf == b) pending_[x] = Binding{};
        if (meta_pending_[x].valid && meta_pending_[x].buf == b) meta_pending_[x] = Binding{};
        if (active_[x].valid && active_[x].buf == b) active_[x] = Binding{};
        if (meta_active_[x].valid && meta_active_[x].buf == b) meta_active_[x] = Binding{};
    }
}

void DmaEngine::token(const DmaCmd& c, uint8_t resp) {
    if (inflight_mm_) --inflight_mm_;  // in flight until its token is read (B1387)
    const unsigned b = c.buf & 1u;
    if (inflight_[b]) --inflight_[b];
    if (resp != 0) {
        if (st_[b] == Fsm::Write || st_[b] == Fsm::Drain) axi_err_[b] = true;
        lv_stop_[b] = true;  // last_valid_line stops at the first response not OKAY
        if (ev_) ev_->dma_axi_error(c.awid(), resp, static_cast<uint32_t>(c.addr), epoch_);
    } else if (!c.meta && c.eol && !lv_stop_[b] && st_[b] != Fsm::Free) {
        lv_line_[b][c.vc & 1] = c.line;
        lv_any_[b][c.vc & 1] = true;
    }
    update_last_valid(b);
}

void DmaEngine::update_last_valid(unsigned b) {
    // The smaller value over the channels that joined; 0xFFFF when any has none (B1384).
    uint32_t v = 0xFFFFFFFFu;
    bool none = false, any = false;
    for (unsigned x = 0; x < 2; ++x) {
        if (!joined_[b][x]) continue;
        any = true;
        if (!lv_any_[b][x]) none = true;
        else v = std::min<uint32_t>(v, lv_line_[b][x]);
    }
    const uint16_t lv = (!any || none) ? 0xFFFF : static_cast<uint16_t>(v);
    if (lv != last_lv_reported_[b]) {
        last_lv_reported_[b] = lv;
        if (ev_) ev_->dma_set_last_valid_line(b, lv);
    }
}

void DmaEngine::set_state(unsigned b, Fsm s) {
    const Fsm old = st_[b];
    if (old == Fsm::Write && s != Fsm::Write) leave_write(b);
    st_[b] = s;
    if (s == Fsm::Free) soft_seen_[b] = false;
    if (!ev_) {
        if (s == Fsm::SwValid) outcomes_.push_back({buf_fid_[b], DmaOutcome::Valid});
        return;
    }
    switch (s) {
    case Fsm::SwValid:
        ev_->dma_set_buffer(b, BufState::SwOwnedValid, 0);
        ev_->dma_buf_done(true, epoch_);
        outcomes_.push_back({buf_fid_[b], DmaOutcome::Valid});
        break;
    case Fsm::SwError:
        ev_->dma_set_buffer(b, BufState::SwOwnedError, 0);
        ev_->dma_buf_done(false, epoch_);
        outcomes_.push_back({buf_fid_[b], DmaOutcome::ErrorReleased});
        break;
    case Fsm::Free:
        ev_->dma_set_buffer(b, BufState::HwOwned, 0);
        if (old == Fsm::Abort) outcomes_.push_back({buf_fid_[b], DmaOutcome::Rewound});
        break;
    default: break;
    }
}

bool DmaEngine::would_change(unsigned b) const {
    const Shadow& s = sh_[b];
    bool all_done = ended_[b], line_err = false;
    for (unsigned x = 0; x < 2; ++x) {
        const uint16_t exp = s.tpg ? s.tpg_height : rec_lines_[b][x];
        if (joined_[b][x]) all_done = all_done && rec_seen_[b][x] && lines_[b][x] == exp;
        if (rec_seen_[b][x] && (lines_[b][x] > exp || (moved_[b][x] && lines_[b][x] < exp))) line_err = true;
    }
    const bool abort_req = abort_all_now_ || bind_drop_[b] || wr_err_[b] || axi_err_[b] || line_err || !cfg_.enable;
    switch (st_[b]) {
    case Fsm::Write: return abort_req || all_done;
    case Fsm::Drain: return axi_err_[b] || inflight_[b] == 0;
    case Fsm::Abort: return inflight_[b] == 0;
    default: return false;
    }
}

void DmaEngine::manage() {
    for (unsigned b = 0; b < 2; ++b) {
        const Shadow& s = sh_[b];
        bool all_done = ended_[b], line_err = false;
        for (unsigned x = 0; x < 2; ++x) {
            const uint16_t exp = s.tpg ? s.tpg_height : rec_lines_[b][x];
            if (joined_[b][x]) all_done = all_done && rec_seen_[b][x] && lines_[b][x] == exp;
            if (rec_seen_[b][x] && (lines_[b][x] > exp || (moved_[b][x] && lines_[b][x] < exp))) line_err = true;
        }
        // abort_req (B1383): abort_all, bind_drop, write error, AXI error, line
        // count error, dma_enable cleared. A buffer in ST_DRAIN is not aborted by
        // these, only by an AXI error or soft_reset (B1397).
        const bool abort_req = abort_all_now_ || bind_drop_[b] || wr_err_[b] || axi_err_[b] || line_err || !cfg_.enable;
        switch (st_[b]) {
        case Fsm::Write:
            if (abort_req) set_state(b, Fsm::Abort);  // ST_ABORT has priority (B1397)
            else if (all_done) set_state(b, Fsm::Drain);
            break;
        case Fsm::Drain:
            if (axi_err_[b]) set_state(b, Fsm::Abort);
            else if (inflight_[b] == 0) set_state(b, Fsm::SwValid);
            break;
        case Fsm::Abort:
            if (inflight_[b] == 0) set_state(b, (s.policy && !soft_seen_[b]) ? Fsm::SwError : Fsm::Free);
            break;
        default: break;
        }
        bind_drop_[b] = wr_err_[b] = axi_err_[b] = false;
    }
}

void DmaEngine::end_cycle(const DmaFcIn& now, std::array<bool, 2> release_buf) {
    for (unsigned x = 0; x < 2; ++x) {
        fresh_[x] = pend_load_[x] || (fresh_[x] && !sof_seen_[x]);
        meta_fresh_[x] = pend_load_[x] || (meta_fresh_[x] && !meta_sof_seen_[x]);
    }
    pend_load_ = {};
    // End & drop decoder (B1353).
    for (unsigned s = 0; s < 2; ++s)
        if (now.capture_end[s] && slot_ok_[s]) {
            const unsigned b = slot_buf_[s];
            ended_[b] = true;
            if (now.capture_dropped[s]) bind_drop_[b] = true;
            slot_ok_[s] = false;
        }
    manage();
    // An open burst whose binding was lost is released by a SKIP (B1374 skip).
    if (raw_.beats && !(active_[raw_.vc].valid && writing(raw_.buf)) && raw_cmds_.size() < p_.cmd_fifo) raw_push(true);
    if (pay_.beats && !(meta_active_[pay_.vc].valid && writing(pay_.buf)) && meta_cmds_.size() < p_.cmd_fifo)
        meta_pay_push(true);
    note_meta_fifos();
    for (unsigned b = 0; b < 2; ++b)
        if (release_buf[b] && (st_[b] == Fsm::SwValid || st_[b] == Fsm::SwError)) set_state(b, Fsm::Free);
    // Registered for the Frame Binder of the next cycle.
    cap_start_q_ = now.capture_start;
    cap_fid_q_ = now.slot_frame_id;
    ev_fs_q_ = now.ev_fs;
    ev_vc_q_ = now.ev_vc;
    lead_vc_q_ = now.lead_vc;
    abort_all_now_ = false;
    update_busy();
}

// ---------------------------------------------------------------- AXI Engine

bool DmaEngine::cmd_ready() const {
    auto ok = [&](const std::deque<DmaCmd>& q) { return !q.empty() && (q.front().skip || inflight_mm_ < p_.max_outstanding); };
    return ok(meta_cmds_) || ok(raw_cmds_);
}

bool DmaEngine::take_cmd(DmaCmd& c) {
    auto ok = [&](const std::deque<DmaCmd>& q) { return !q.empty() && (q.front().skip || inflight_mm_ < p_.max_outstanding); };
    // The metadata queue first, at burst boundaries (B1387).
    std::deque<DmaCmd>* q = ok(meta_cmds_) ? &meta_cmds_ : ok(raw_cmds_) ? &raw_cmds_ : nullptr;
    if (!q) return false;
    c = std::move(q->front());
    q->pop_front();
    if (c.meta) meta_beats_ -= c.beats;
    else raw_beats_ -= c.beats;
    if (!c.skip) {
        c.seq = ++seq_;
        id_order_[c.awid()].push_back(c.seq);
        ++inflight_mm_;
        ++issued_;
        max_inflight_ = std::max(max_inflight_, inflight_mm_);
    }
    return true;
}

void DmaEngine::complete(const DmaCmd& c, uint8_t resp) {
    if (c.epoch != axi_epoch_) return;  // abandoned by resetn (B1328)
    early_.push_back({c, resp});
    // Responses of one identifier are delivered in issue order (B1387).
    for (bool progress = true; progress;) {
        progress = false;
        for (auto it = early_.begin(); it != early_.end(); ++it) {
            auto& order = id_order_[it->first.awid()];
            if (!order.empty() && order.front() == it->first.seq) {
                order.pop_front();
                cpl_.push_back(*it);
                early_.erase(it);
                progress = true;
                break;
            }
        }
    }
}

// ---------------------------------------------------------------- observation

std::vector<std::pair<uint16_t, DmaOutcome>> DmaEngine::take_outcomes() {
    std::vector<std::pair<uint16_t, DmaOutcome>> v;
    v.swap(outcomes_);
    return v;
}

bool DmaEngine::busy() const {
    for (const Fsm s : st_)
        if (s == Fsm::Write || s == Fsm::Drain || s == Fsm::Abort) return true;
    return false;
}

void DmaEngine::update_busy() {
    const bool b = busy();
    if (b != busy_) {
        busy_ = b;
        if (ev_) ev_->dma_busy(b);
    }
}

bool DmaEngine::quiescent() const {
    if (!cpl_.empty() || ev_fs_q_ || cap_start_q_[0] || cap_start_q_[1] || dma_drop_out_ || !outcomes_.empty())
        return false;
    if (cfg_.abort) {
        for (unsigned b = 0; b < 2; ++b)
            if (st_[b] == Fsm::Write) return false;
    }
    for (unsigned b = 0; b < 2; ++b)
        if (would_change(b)) return false;
    if (raw_.beats && !(active_[raw_.vc].valid && writing(raw_.buf))) return false;
    if (pay_.beats && !(meta_active_[pay_.vc].valid && writing(pay_.buf))) return false;
    return true;
}

}  // namespace fx1::csi2
