// DMA (MAS14 Block No. 13): Frame Binder, Pixel Writer, Metadata Writer and
// Buffer Manager in sys_clk (cycle model, plain C++), and the bookkeeping of
// the AXI Engine whose AXI4 writes the controller issues in mm_aclk.
//
// Layout of one buffer b (Table 6-74, migration ABI V0.4): RAW ch0 at B, RAW
// ch1 at B + R, metadata ch0 at B + 2R, metadata ch1 at B + 2R + M, with
// B = DMA_BUFFERb_ADDR, R = DMA_BUFFER_SIZE, M = META_AREA_SIZE, bits 2:0 of
// each ignored at the claim. AXI IDs are {stream, buffer}: 0/1 RAW, 2/3 META.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

#include "fx1_csi2/frame_control.h"
#include "fx1_csi2/stream_out.h"

namespace fx1::csi2 {

// Ownership state of a ping-pong buffer (BUFFER_OWNERSHIP encoding).
enum class BufState : uint8_t { HwOwned = 0, SwOwnedValid = 1, SwOwnedError = 2 };

// Static DMA configuration, from the CSR. Sampled per buffer at its claim
// (shadow, B1381); a later CSR write takes effect at the next claim.
struct DmaConfig {
    bool enable = false, start = false, abort = false, err_policy_release = true;
    std::array<uint32_t, 2> base{};
    uint32_t size = 0;                 // DMA_BUFFER_SIZE: RAW region of one channel
    uint16_t bytes_per_line = 0;
    uint8_t line_padding = 0;
    uint8_t max_burst_len = 0xFF;      // beats - 1
    uint8_t qos = 0, prot = 0, max_outstanding = 0;  // max_outstanding: MAX_OUTSTANDING parameter (RO)
    uint32_t meta_area_size = 0;       // META_AREA_SIZE
};

// One command of the RAW or metadata command FIFO, with its data beats
// (store-and-forward, B1359): a WRITE (one AXI burst) or a SKIP (beats of an
// aborted burst popped without a write).
struct DmaCmd {
    bool skip = false;
    bool meta = false;        // stream: 0 RAW, 1 metadata
    uint8_t buf = 0;
    uint64_t addr = 0;        // 8-byte aligned start of the burst
    unsigned beats = 0;
    std::vector<uint8_t> data;   // beats x 8 bytes
    std::vector<uint8_t> strb;   // beats x 8 TLM byte enables (0xFF enabled, 0x00 disabled)
    uint8_t qos = 0, prot = 0;
    uint8_t vc = 0;
    uint16_t line = 0;
    bool eol = false;          // RAW: the burst closes a line
    uint32_t epoch = 0;        // reset epoch at the issue (VP bookkeeping)
    uint64_t seq = 0;          // issue order (completion bookkeeping)
    uint8_t awid() const { return static_cast<uint8_t>((meta ? 2u : 0u) | (buf & 1u)); }
};

// Register-side services and events of the DMA (implemented by the controller).
class DmaEvents {
public:
    virtual ~DmaEvents() = default;
    // Ownership of a buffer and, at its claim, its FRAME_ID half (frame_id 0: unchanged).
    virtual void dma_set_buffer(unsigned side, BufState s, uint16_t frame_id) = 0;
    virtual void dma_set_last_valid_line(unsigned side, uint16_t line) = 0;  // BUFFER_ERROR_INFO
    virtual void dma_set_active_buffer(unsigned side) = 0;                    // DMA_STATUS.active_buffer
    virtual void dma_busy(bool busy) = 0;                 // any buffer in ST_WRITE / ST_DRAIN / ST_ABORT
    virtual void dma_buf_done(bool ok, uint32_t epoch) = 0;     // IRQ 16 / 17
    virtual void dma_overflow(uint32_t epoch) = 0;              // dma_buffer_overflow: IRQ 13, sticky bit 19
    virtual void dma_axi_error(uint8_t awid, uint8_t resp, uint32_t addr, uint32_t epoch) = 0;  // IRQ 18
};

// Outcomes of a capture on the DMA path, for the VP capture observer: the
// claim decision (Claimed / Refused = dma_drop / NotTaking), then the end of
// a claimed buffer (Valid / ErrorReleased / Rewound). Claimed appended last.
enum class DmaOutcome : uint8_t { None, NotTaking, Valid, ErrorReleased, Rewound, Refused, Claimed };

struct DmaParams {
    unsigned raw_fifo_beats = 512;       // RAW_FIFO_DEPTH
    unsigned cmd_fifo = 16;              // CMD_FIFO_DEPTH (per stream)
    unsigned max_burst_beats = 256;      // MAX_BURST_BEATS
    unsigned meta_fifo_beats = 64;       // META_DATA_FIFO_DEPTH
    unsigned meta_max_burst_beats = 32;  // META_MAX_BURST_BEATS
    unsigned max_outstanding = 8;        // MAX_OUTSTANDING
};

// Frame Context outputs the DMA reads in a cycle.
struct DmaFcIn {
    std::array<bool, 2> capture_start{}, capture_end{}, capture_dropped{};
    bool ev_fs = false;
    uint8_t ev_vc = 0, lead_vc = 0;
    std::array<uint8_t, 2> ctx_slot{};    // registers: valid from the cycle after ev_fs
    std::array<bool, 2> ctx_orphan{};
    std::array<uint16_t, 2> slot_frame_id{};
};

class DmaEngine {
public:
    static constexpr unsigned kRecordWords = FrameContext::kRecordWords;
    enum class Fsm : uint8_t { Free, Write, Drain, Abort, SwValid, SwError };

    explicit DmaEngine(DmaParams p = {}) : p_(p) {}
    void set_events(DmaEvents* e) { ev_ = e; }

    // resetn / full_reset (full): every state, AXI Engine bookkeeping included
    // (resetn abandons the writes in flight, B1328). soft_reset: buffers in
    // ST_WRITE / ST_DRAIN are aborted and return to ST_FREE once their writes in
    // flight are back, every binding is set to discard, software-owned buffers
    // keep their state; queued commands complete normally (B1327).
    void reset(bool full);

    // ---- sys_clk side, one cycle --------------------------------------------
    // Start of a cycle: configuration, active_sel and tpg_height_shadow for a
    // claim, Frame Binder (registered capture_start / ev_fs of the previous
    // cycle, ctx_slot / ctx_orphan registers), completion tokens.
    void begin_cycle(const DmaConfig& cfg, bool active_sel, uint16_t tpg_height, const DmaFcIn& fc_regs);
    // fbd_ready for the beat at the head of the Format Bridge DMA FIFO (B1364).
    bool fbd_ready(bool valid, const OutBeat& b) const;
    // Pixel Writer: one fbd beat accepted this cycle (valid && fbd_ready).
    void beat(const OutBeat& b);
    // Metadata Writer.
    bool meta_ready() const;
    void meta_word(const MetaWord& w);
    // Control FSM dma_abort_req (first cycle of ST_HOLD).
    void abort_req() { abort_req_ = true; }
    // Frame Context outputs of this cycle (capture_end for the end/drop decoder,
    // capture_start / ev_fs registered for the next cycle) and BUFFER_RELEASE.
    void end_cycle(const DmaFcIn& fc_now, std::array<bool, 2> release_buf);
    bool take_dma_drop() {
        const bool d = dma_drop_out_;
        dma_drop_out_ = false;
        return d;
    }

    // ---- AXI Engine (mm_aclk) -------------------------------------------------
    // Next command to execute, metadata first, at most MAX_OUTSTANDING WRITEs
    // in flight. A SKIP is taken like a WRITE and needs no response.
    bool cmd_ready() const;
    bool take_cmd(DmaCmd& c);
    // Write response of a WRITE taken earlier (BRESP 0 OKAY, 2 SLVERR, 3 DECERR).
    // Responses of one AXI ID are delivered to Buffer Manager in issue order.
    void complete(const DmaCmd& c, uint8_t resp);

    // ---- observation -----------------------------------------------------------
    bool busy() const;
    bool quiescent() const;
    uint32_t epoch() const { return epoch_; }
    unsigned raw_fifo_beats() const { return raw_beats_; }
    unsigned max_raw_fifo_beats() const { return max_raw_beats_; }
    unsigned inflight() const { return inflight_mm_; }
    unsigned max_inflight() const { return max_inflight_; }
    uint64_t writes_issued() const { return issued_; }
    uint64_t meta_records_written() const { return rec_written_; }
    // Metadata Writer FIFOs (V8 review F3): commands queued and data beats held
    // (queued bursts + the open payload burst), now and high-water.
    unsigned meta_cmds_queued() const { return static_cast<unsigned>(meta_cmds_.size()); }
    unsigned max_meta_cmds() const { return max_meta_cmds_; }
    unsigned meta_fifo_used() const { return meta_beats_ + pay_.beats; }
    unsigned max_meta_fifo_beats() const { return max_meta_beats_; }
    Fsm buffer_fsm(unsigned b) const { return st_[b & 1]; }
    std::vector<std::pair<uint16_t, DmaOutcome>> take_outcomes();

private:
    DmaEngine(DmaParams p, DmaEvents* ev, uint32_t epoch);  // reset(true)
    struct Binding {
        bool valid = false;
        uint8_t buf = 0;
    };
    struct Shadow {
        uint64_t base = 0, raw = 0, meta = 0;
        uint32_t bpl = 0, stride = 0;
        unsigned max_beats = 256;
        uint8_t qos = 0, prot = 0;
        bool policy = true, tpg = false;
        uint16_t tpg_height = 0;
    };
    // Open burst of a writer.
    struct Open {
        unsigned beats = 0;
        uint64_t addr = 0;
        uint8_t vc = 0, buf = 0;
        bool bound = false;
        std::vector<uint8_t> data, strb;
        uint16_t line = 0;
        bool eol = false;
    };

    // Frame Binder
    void binder(const DmaFcIn& regs);
    int pick() const;
    // Pixel Writer
    void raw_push(bool skip);
    // Metadata Writer
    void meta_payload(const MetaWord& w);
    void meta_pay_push(bool skip);
    void meta_record_push();
    // Buffer Manager
    void claim(unsigned b, uint8_t lead_vc, uint16_t frame_id);
    void set_state(unsigned b, Fsm s);
    void leave_write(unsigned b);
    void manage();
    bool would_change(unsigned b) const;  // manage() would move buffer b without new input
    void token(const DmaCmd& c, uint8_t resp);
    void update_last_valid(unsigned b);
    void update_busy();
    bool writing(unsigned b) const { return st_[b & 1] == Fsm::Write; }
    unsigned max_meta_beats(unsigned b) const;
    unsigned record_cmds_worst() const;
    void meta_word_body(const MetaWord& w);
    void note_meta_fifos();

    DmaParams p_;
    DmaEvents* ev_ = nullptr;
    uint32_t epoch_ = 0;
    DmaConfig cfg_;
    bool active_sel_ = false;
    uint16_t tpg_height_ = 0;

    // Frame Binder state
    std::array<bool, 2> cap_start_q_{};
    bool ev_fs_q_ = false;
    uint8_t ev_vc_q_ = 0, lead_vc_q_ = 0;
    std::array<uint16_t, 2> cap_fid_q_{};
    std::array<bool, 2> slot_ok_{};
    std::array<uint8_t, 2> slot_buf_{};
    std::array<Binding, 2> pending_{}, meta_pending_{};
    std::array<bool, 2> pend_load_{};
    unsigned last_buf_ = 1;
    bool dma_drop_out_ = false, abort_req_ = false, abort_all_now_ = false;

    // Pixel Writer
    std::array<Binding, 2> active_{};
    std::array<bool, 2> fresh_{}, sof_seen_{}, meta_sof_seen_{};
    std::array<uint16_t, 2> line_idx_{};
    uint32_t line_bytes_ = 0;
    Open raw_;
    std::deque<DmaCmd> raw_cmds_;
    unsigned raw_beats_ = 0, max_raw_beats_ = 0;  // RAW data FIFO occupancy (beats)

    // Metadata Writer
    std::array<Binding, 2> meta_active_{};
    std::array<bool, 2> meta_fresh_{};
    std::array<uint64_t, 2> pay_ptr_{};
    Open pay_;
    std::array<uint32_t, kRecordWords> rec_words_{};
    std::array<uint8_t, kRecordWords> rec_be_{};
    unsigned rec_n_ = 0;
    uint8_t rec_vc_ = 0;
    int rec_buf_ = -1;              // -1: DROP
    bool ra_full_ = false;
    std::deque<DmaCmd> meta_cmds_;
    unsigned meta_beats_ = 0;       // metadata data FIFO occupancy of the queued bursts (beats)
    unsigned max_meta_cmds_ = 0, max_meta_beats_ = 0;  // high-water (observation)

    // Buffer Manager
    std::array<Fsm, 2> st_{Fsm::Free, Fsm::Free};
    std::array<Shadow, 2> sh_{};
    std::array<std::array<bool, 2>, 2> joined_{}, rec_seen_{}, moved_{}, lv_any_{};
    std::array<std::array<uint16_t, 2>, 2> lines_{}, rec_lines_{}, lv_line_{};
    std::array<bool, 2> ended_{}, bind_drop_{}, wr_err_{}, axi_err_{}, soft_seen_{}, lv_stop_{};
    std::array<unsigned, 2> inflight_{};
    std::array<uint16_t, 2> buf_fid_{};
    std::array<uint16_t, 2> last_lv_reported_{0xFFFF, 0xFFFF};
    bool busy_ = false;

    // AXI Engine bookkeeping (mm_aclk side) and the completion FIFO
    uint32_t axi_epoch_ = 0;  // advanced by resetn only: writes of an older epoch are abandoned
    unsigned inflight_mm_ = 0, max_inflight_ = 0;
    uint64_t seq_ = 0, issued_ = 0, rec_written_ = 0;
    std::array<std::deque<uint64_t>, 4> id_order_{};          // issue order per AXI ID
    std::vector<std::pair<DmaCmd, uint8_t>> early_;           // responses waiting for an older one of the same ID
    std::deque<std::pair<DmaCmd, uint8_t>> cpl_;              // completion tokens, read in sys_clk

    std::vector<std::pair<uint16_t, DmaOutcome>> outcomes_;
};

}  // namespace fx1::csi2
