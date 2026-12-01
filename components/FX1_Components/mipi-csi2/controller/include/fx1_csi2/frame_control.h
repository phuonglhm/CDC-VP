// Frame Context & Metadata Capture (MAS14 Block No. 9, with Record Builder)
// and Control FSM (Block No. 10). Same cycle model as pixel_path.h (C24).
#pragma once

#include <array>
#include <cstdint>
#include <deque>

#include "fx1_csi2/packet_analyzer.h"

namespace fx1::csi2 {

// ---------------------------------------------------------------- Block 9

struct FcConfig {
    bool core_enable = true;
    bool fnum_check_en = false, metadata_capture_en = false, emb_extract_en = false;  // METADATA_DT_CONFIG
    uint16_t expected_width = 0, expected_height = 0;                                 // EXPECTED_RESOLUTION
    uint32_t record_id = 0;                                                           // METADATA_RECORD_ID
    std::array<uint32_t, 2> emb_cfg{};                                                // EMB_EXTRACT_CFG0/1
    bool active_sel = false;  // event source: 0 = Packet Analyzer, 1 = Test Pattern Generator
    // Event Source Select inputs (Table 6-41). dual_vc of the sensor path is 1 in
    // MAS14; the VP build parameter SENSOR_EXPOSURES (migration Q2) gives 0 for a
    // single-exposure sensor (capture closes at its Frame End, CSR14 RD!G123).
    bool sensor_dual_vc = false;
    bool vc_exposure_map = false;  // PROTOCOL_CONFIG.vc_exposure_map: lead channel of the sensor path
    bool tpg_dual_vc_en = false;   // TPG_CONTROL.tpg_dual_vc_en
    // Derived by begin_cycle (Event Source Select), not set by the caller.
    bool dual_vc = false;
    uint8_t lead_vc = 0;
};

// Published channel registers: VCn_IMAGE_INFO1/2, EMBEDDED_DATA_INFO_VCn,
// EMB_EXTRACT_VCn_VALm.
struct FrameInfo {
    uint16_t line_count = 0, byte_count = 0;
    uint8_t data_type = 0;
    bool width_mismatch = false, height_mismatch = false;
    uint16_t emb_words = 0;
    uint8_t emb_lines = 0;
    std::array<uint32_t, 2> extract{};
};

// One entry of the metadata staging FIFO (meta_* towards the DMA, B0896
// ports 41-43): a record word (kind 0) or an embedded payload word (kind 1).
struct MetaWord {
    uint32_t data = 0;
    uint8_t byte_en = 0xF;
    bool last = false;  // last word of a record or of an embedded line
    bool kind = false;  // 0 = record, 1 = embedded payload
    uint8_t vc = 0;
    bool sof = false;   // first payload word of the channel's frame written into the FIFO
};

// Pulses and events of one sys_clk cycle.
struct FcCycleOut {
    std::array<bool, 2> capture_start{}, capture_end{}, capture_dropped{};  // per slot
    // VP observer: the capture ending was closed by the next Frame Start
    // (Frame End lost, ctx_sync_close); the CSI still counts it delivered.
    std::array<bool, 2> capture_missing_fe{};
    bool ev_fs = false;
    uint8_t ev_vc = 0;
    bool capture_done = false;               // a capture ended and was not dropped
    uint64_t done_timestamp = 0;             // slot_timestamp published with capture_done
    unsigned frames_ended = 0;               // slots ending in this cycle (FRAME_COUNT)
    std::array<bool, 2> err_frame_num{};     // per channel
    std::array<bool, 2> err_resolution{};    // per channel
    std::array<bool, 2> published{};         // published registers of the channel reloaded
    bool meta_overflow = false;              // a payload word was lost on a full staging FIFO
};

class FrameContext {
public:
    static constexpr unsigned kRecordWords = 9;        // RECORD_WORDS = 7 + N_EXTRACT (N_EXTRACT = 2)
    static constexpr unsigned kMetaFifoDepth = 16;     // META_FIFO_DEPTH (default, T5)
    static constexpr uint8_t kRecordVersion = 0x01;

    // resetn / full_reset (full) or soft_reset: contexts, slots, record banks,
    // published registers and Record Builder. The frame_id counter survives
    // soft_reset (the timestamp counter is the controller's).
    void reset(bool full);
    // Start of a cycle: configuration, timestamp counter (integer ns) and the
    // capture_drop command of Control FSM (applied to the attachments held
    // before the frame events of the cycle). meta_ready: the DMA takes the head
    // of the staging FIFO at the end of this cycle when it is valid.
    void begin_cycle(const FcConfig& cfg, uint64_t now_ns, bool capture_drop, uint8_t drop_vc_mask);
    // Frame events of the selected source (Event Source Select is done by the
    // caller from active_sel).
    void frame_start(unsigned vc, uint16_t frame_number);
    void frame_end(unsigned vc);
    // Payload after the discard gate of Packet Analyzer (sensor path only).
    void image_beat(const PayloadBeat& b);
    void emb_beat(const PayloadBeat& b);
    // End of the cycle: capture ends, Record Builder, staging FIFO. meta_pop:
    // the DMA accepted the head word in this cycle (meta_valid && meta_ready).
    const FcCycleOut& end_cycle(bool meta_pop);

    // Staging FIFO towards the DMA (meta_* ports).
    bool meta_valid() const { return !fifo_.empty(); }
    const MetaWord& meta_head() const { return fifo_.front(); }
    bool meta_overflow_sticky() const { return meta_overflow_; }

    // Live context (Interrupt & Error Aggregator). cur_frame_id is the
    // registered value: it changes in the cycle after ev_fs of the channel
    // (B0923). frame_id_now is the value after this cycle's frame events, used
    // for the VP tags of the pixel path.
    uint16_t cur_frame_id(unsigned vc) const { return cur_fid_q_[vc & 1]; }
    uint16_t frame_id_now(unsigned vc) const;
    uint16_t cur_line(unsigned vc) const { return geo_[vc & 1].line_count; }
    const FrameInfo& published(unsigned vc) const { return pub_[vc & 1]; }
    uint64_t slot_timestamp(unsigned s) const { return slot_[s & 1].timestamp; }
    uint16_t slot_frame_id(unsigned s) const { return slot_[s & 1].frame_id; }
    // VP observer (direct CSI->ISP): 64-bit capture sequence, from 1 and +1 at
    // every capture start, never reset by resetn / soft_reset / full_reset.
    uint64_t slot_seq(unsigned s) const { return slot_[s & 1].seq; }
    uint64_t cur_capture_seq(unsigned vc) const;
    // TEST ONLY: presets the FRAME_ID counter (the next capture gets v + 1) so
    // a fixture can cross its 14-bit wrap without 16383 captures.
    void debug_set_frame_id_counter(uint16_t v) { frame_id_cnt_ = static_cast<uint16_t>(v & 0x3FFF); }
    bool orphan(unsigned vc) const { return ch_[vc & 1].orphan; }
    bool channel_active(unsigned vc) const { return ch_[vc & 1].active; }
    unsigned channel_slot(unsigned vc) const { return ch_[vc & 1].slot; }
    bool slot_open(unsigned s) const { return slot_[s & 1].open; }
    bool slot_rec_pending(unsigned s) const;
    uint8_t lead_vc() const { return cfg_.lead_vc; }
    bool dual_vc() const { return cfg_.dual_vc; }
    bool quiescent() const;

private:
    struct Channel {
        bool active = false, orphan = true;
        uint8_t slot = 0;
        uint16_t last_fnum = 0;
        bool fnum_err = false;
        bool ovf_frame = false;  // a payload word of this frame was lost (Record Builder)
        bool sof_pending = false;  // meta_sof still to be set on the next payload word
    };
    struct Slot {
        bool open = false, wait_lag = false, dropped = false;
        uint16_t frame_id = 0;
        uint64_t timestamp = 0;
        uint32_t record_id = 0;
        uint64_t seq = 0;          // VP observer
        bool sync_closed = false;  // VP observer: closed by the next FS
    };
    struct Geometry {
        uint16_t byte_acc = 0, byte_count_last = 0, line_count = 0;
        uint8_t dt = 0;
        bool width_mismatch = false;
        uint16_t exp_w = 0, exp_h = 0;
    };
    struct Embedded {
        uint16_t words = 0;
        uint8_t lines = 0;
        uint32_t byte_ptr = 0;
        std::array<uint32_t, 2> extract{};  // kept across frames (cleared by reset)
    };
    // Record bank of a channel (Context Latch, B0931).
    struct Bank {
        uint16_t line_count = 0, byte_count = 0;
        uint8_t dt = 0;
        bool width_mismatch = false, height_mismatch = false, fnum_err = false, ovf = false;
        uint16_t emb_words = 0;
        uint8_t emb_lines = 0;
        std::array<uint32_t, 2> extract{};
    };
    // Record Builder queue entry. The bank content is copied into the entry at
    // the close (VP disposition D73, OQ15): MAS B0931/B0938 describe one bank per
    // channel, which a second close of the same channel would overwrite while the
    // first record still waits for the staging FIFO; the copy keeps each record
    // bound to its own capture, the identity fields still come from the slot.
    struct RecReq {
        uint8_t vc = 0, slot = 0;
        bool abort = false;
        Bank bank{};
    };
    enum class RecState : uint8_t { Idle, Record, Pop };

    void open_channel(unsigned vc);
    void load_bank(unsigned vc);
    void close_channel(unsigned vc, bool sync);
    bool attached_active(unsigned s) const;
    bool slot_free(unsigned s) const { return !slot_[s].open && !slot_rec_pending(s); }
    uint32_t record_word(const RecReq& r, unsigned idx) const;
    void push_payload(const PayloadBeat& b);

    FcConfig cfg_;
    uint64_t now_ns_ = 0;
    std::array<Channel, 2> ch_{};
    std::array<Slot, 2> slot_{};
    std::array<Geometry, 2> geo_{};
    std::array<Embedded, 2> emb_{};
    std::array<Bank, 2> bank_{};
    std::array<FrameInfo, 2> pub_{};
    std::array<uint16_t, 2> cur_fid_q_{};
    unsigned last_alloc_ = 0;
    bool any_alloc_ = false;
    uint16_t frame_id_cnt_ = 0;
    uint64_t seq_cnt_ = 0;  // VP observer: survives every reset
    bool prev_active_sel_ = false;
    bool prev_core_enable_ = true;
    // Record Builder.
    std::deque<RecReq> queue_;  // two entries (B0938)
    RecState rec_st_ = RecState::Idle;
    unsigned word_idx_ = 0;
    bool payload_this_cycle_ = false;
    bool pending_payload_valid_ = false;
    PayloadBeat pending_payload_{};
    std::deque<MetaWord> fifo_;
    bool meta_overflow_ = false;  // sticky, BUFFER_STATUS bit 18
    FcCycleOut out_;
};

// ---------------------------------------------------------------- Block 10

struct CtlIn {
    bool err_ecc2 = false, err_lane_abort = false;  // channel unknown
    uint8_t err_crc = 0, err_wc = 0;               // bit n: error on VC n
    bool err_wc_unknown = false;                   // truncated header (C21), channel unknown (C31)
    bool lb_full = false, lb_overflow = false, fb_overflow = false;
    bool core_enable = true, axis_enable = false, active_sel = false;
    std::array<bool, 2> capture_start{}, capture_end{}, capture_dropped{};
    bool ev_fs = false;
    uint8_t ev_vc = 0, lead_vc = 0;
    bool dma_drop = false;  // from the DMA (M4); 0 in M3b
    // Appended last (V4.3): STREAM_CONFIG.stream_follow_dma_drop.
    bool follow_dma_drop = false;
};

// Static configuration read by the Drop FSM command outputs (Figure 642).
struct CtlCfg {
    bool vc_exposure_map = false;  // PROTOCOL_CONFIG bit 12
    bool tpg_dual_vc_en = false;   // TPG_CONTROL bit 2
};

// Commands of Control FSM, registered: valid for the whole cycle.
struct CtlOut {
    uint8_t force_discard = 3;
    bool lb_flush = false, fb_flush = false, rx_ctx_clear = false;
    bool asm_abort_req = false;
    uint8_t asm_abort_mask = 0;
    bool capture_drop = false;
    uint8_t drop_vc_mask = 0;
    bool dma_abort_req = false;
    // Appended last (V4.3): skip on a DMA-only drop (B1046, B1290).
    bool asm_skip_req = false;
    uint8_t asm_skip_mask = 0;
};

class ControlFsm {
public:
    enum class State : uint8_t { Idle, Run, Hold, Flush, Skip };
    static constexpr unsigned kHoldCycles = 2;  // HOLD_CYCLES = OUT_PIPE_STAGES + 1
    void reset();
    CtlOut outputs(bool active_sel, const CtlCfg& cfg = {}) const;
    // One edge; returns frame_drop_pulse of this cycle.
    bool clock(const CtlIn& in);
    State state() const { return st_; }
    uint8_t discard() const { return discard_; }
    bool quiescent(bool core_enable, bool axis_enable) const;
    // VP observer (read only): a drop / stop sequence that ends in a stream
    // abort request is in progress (HOLD, FLUSH, or a stream stop latched).
    bool abort_pending() const { return st_ == State::Hold || st_ == State::Flush || stream_stop_q_; }
    bool skip_pending() const { return skip_now_q_; }

private:
    State st_ = State::Idle;
    unsigned hold_cnt_ = 0;
    uint8_t discard_ = 3;
    bool lead_seen_ = false, drop_now_q_ = false, core_enable_q_ = false, axis_enable_q_ = false,
         stream_stop_q_ = false, drop_pend_ = false, skip_now_q_ = false;
    uint8_t lead_vc_q_ = 0;
    std::array<bool, 2> cap_open_{}, dma_mark_{};
    unsigned last_slot_ = 0;
};

}  // namespace fx1::csi2
