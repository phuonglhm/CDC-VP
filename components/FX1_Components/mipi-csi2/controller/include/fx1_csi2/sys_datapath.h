// The sys_clk domain of the receiver as one cycle model: the asynchronous FIFO
// after Lane Management, Packet Analyzer (Block No. 3) and Blocks No. 4 to 12
// (spec_decisions C24-C26). Plain C++: the controller calls cycle() on every
// sys_clk edge; unit tests drive it directly with merged words.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>

#include "fx1_csi2/dma_engine.h"
#include "fx1_csi2/error_capture.h"
#include "fx1_csi2/frame_control.h"
#include "fx1_csi2/lane_management.h"
#include "fx1_csi2/packet_analyzer.h"
#include "fx1_csi2/pixel_path.h"
#include "fx1_csi2/stream_out.h"

namespace fx1::csi2 {

// Consumer of the AXI4-Stream master: called once per cycle with the values the
// master drives; returns TREADY for that cycle. A transfer happens when
// tvalid && TREADY.
class AxisSink {
public:
    virtual ~AxisSink() = default;
    virtual bool axis_cycle(bool tvalid, const AxisBeat& beat) = 0;
};

// VP-only read-only observer of the captures (direct CSI->ISP path; contract
// mipi-csi2/docs/DIRECT_CSI_ISP_CONTRACT.md §9, P25). It changes no CSR, IRQ,
// counter, timing or behaviour. `seq` is the 64-bit capture sequence the
// stream beats carry (AxisBeat::vp_capture_seq); `frame_id` the CSI FRAME_ID.
enum class CaptureOutcome { Ok, Dropped, MissingFe };
class CaptureObserver {
public:
    virtual ~CaptureObserver() = default;
    // At the capture's Frame Start (sensor FS / TPG frame), before its SOF beat.
    virtual void capture_start(uint64_t seq, uint16_t frame_id, uint64_t timestamp_ns, uint32_t epoch) = 0;
    // From the capture ledger, per capture as soon as its own outcome is known
    // (its end and the DMA claim decision), not behind an older capture that is
    // still open (V8 review F2); always before its capture_stream_end. Ok:
    // delivered with its FE; MissingFe: closed by the next FS; Dropped: Control
    // FSM drop (stream skip with stream_follow_dma_drop = 1 included).
    virtual void capture_end(uint64_t seq, CaptureOutcome outcome) = 0;
    // The capture has ended, no beat of it remains in the stream path (Line
    // Buffer, Format Bridge stream side, master registers) and no abort beat
    // can still carry it: its last beat (or abort) has left the master or was
    // discarded. Per capture: it may come before that of an older capture
    // whose beats are still held (D2a review F2).
    virtual void capture_stream_end(uint64_t seq) = 0;
    // resetn / soft_reset / full_reset: open captures end with no other event.
    virtual void source_reset(uint32_t epoch) = 0;
};

// Events of the sys_clk domain towards the register file (Interrupt & Error
// Aggregator side). Packet Analyzer events are forwarded through PaEvents,
// payload beats after the discard gate.
class SysEvents {
public:
    virtual ~SysEvents() = default;
    virtual void sys_line_buffer_full() = 0;          // rise(linebuffer_full && !active_sel): IRQ 12
    virtual void sys_line_buffer_overflow() = 0;      // rise(linebuf_overflow): IRQ 13, sticky
    virtual void sys_cdc_overflow() = 0;              // VP: CDC FIFO overflow (C25): IRQ 13
    // Capture events (migration D01/D02, CSR14 RD!G87/G122/G123/G183):
    // frame_drop_pulse of Control FSM (capture_dropped or dma_drop at the end of
    // the capture): IRQ 14 and FRAME_DROP_COUNT.
    virtual void sys_frame_dropped() = 0;
    // Every capture_end: FRAME_COUNT + 1; done (not dropped): TIMESTAMP_LO/HI take
    // the capture's lead-FS timestamp and IRQ 15 (frame_received) is raised.
    virtual void sys_capture_end(uint16_t frame_id, bool done, uint64_t timestamp_ns) = 0;
    // Error Capture Unit wrote ERROR_CAPTURE (Block 11, B1181).
    virtual void sys_error_capture(uint32_t value) = 0;
    // A metadata payload word was lost on a full staging FIFO: BUFFER_STATUS
    // bit 18 (sticky) and IRQ 13 (Block 9 B0939).
    virtual void sys_meta_overflow() = 0;
    virtual void sys_published(unsigned vc, const FrameInfo& info) = 0;
    virtual void sys_resolution_mismatch(unsigned vc) = 0;  // IRQ 20
    virtual void sys_err_wc_align() = 0;                    // IRQ 21
    virtual void sys_fmtbridge_overflow() = 0;              // IRQ 22
    virtual void sys_frame_num_err(unsigned vc) = 0;        // IRQ 23
};

struct SysConfig {
    PaConfig pa;
    FcConfig fc;
    FbConfig fb;
    TpgConfig tpg;
    DmaConfig dma;
    bool core_enable = true;
};

struct SysParams {
    unsigned cdc_depth = 16;          // asynchronous FIFO after Lane Management (C25)
    unsigned cdc_latency_cycles = 2;  // SYNC_STAGES: a word is readable 2 sys_clk edges after its write
    unsigned line_buffer_depth = 2048, full_watermark = 1740;
    unsigned stream_fifo_depth = 16, dma_fifo_depth = 8;
    DmaParams dma;
};

class SysDatapath : private PaEvents {
public:
    explicit SysDatapath(SysParams p = {});
    void set_pa_events(PaEvents* e) { pa_ev_ = e; }
    void set_sys_events(SysEvents* e) { sys_ev_ = e; }
    void set_axis_sink(AxisSink* s) { axis_sink_ = s; }
    void set_capture_observer(CaptureObserver* o) { obs_ = o; }
    void set_epoch(uint32_t e) { epoch_ = e; }  // epoch reported with capture_start
    // Reset Gate of Interrupt & Error Aggregator (MAS14 B1137), owned by the
    // controller: while it holds, the ERROR_CAPTURE triggers are blocked; the
    // Capture Tracker keeps following cur_frame_id (B1141).
    void set_evt_block(std::function<bool()> f) { evt_block_ = std::move(f); }
    void debug_set_frame_id_counter(uint16_t v) { fc_.debug_set_frame_id_counter(v); }  // TEST ONLY

    // rxbyteclkhs side: one word written at time t_ps. A full FIFO loses words (C25).
    void cdc_push(const MergedWord& w, uint64_t t_ps);
    void cdc_flush();
    // core_enable 1 -> 0: Packet FSM to ST_IDLE, per-VC contexts cleared, FIFO
    // flushed, and a stop latched for the rest of the sys_clk domain (C37): it
    // sees core_enable = 0, and the FIFO stays flushed, until the open captures
    // have ended as dropped, Control FSM has reached ST_IDLE (through
    // HOLD/FLUSH when needed) and the stream master has completed the abort
    // (last abort beat accepted), even if core_enable is set again meanwhile.
    void core_disable();
    bool stop_pending() const { return stop_hold_; }

    // soft_reset (full = false) or resetn / full_reset.
    void reset(bool full);
    // One sys_clk edge at time now_ps; now_ns is the timestamp counter.
    void cycle(const SysConfig& cfg, uint64_t now_ps, uint64_t now_ns);
    // No cycle would change any state unless an input changes (C26).
    bool quiescent(const SysConfig& cfg) const;

    // Observation.
    const PacketAnalyzer& packet_analyzer() const { return pa_; }
    void set_rx_payload_observer(RxPayloadObserver* o) { pa_.set_rx_observer(o); }
    const FrameContext& frame_context() const { return fc_; }
    const ControlFsm& control_fsm() const { return ctl_; }
    const LineBuffer& line_buffer() const { return lb_; }
    const FormatBridge& format_bridge() const { return fb_; }
    const AxisMaster& axis_master() const { return axis_; }
    // VP observer bookkeeping: ended captures awaiting their stream boundary,
    // and its bound (each one keeps a beat of the path, one more for the abort).
    std::size_t stream_wait_size() const { return stream_wait_.size(); }
    std::size_t ledger_size() const { return ledger_.size(); }  // VP observer, V8 review F2
    std::size_t stream_wait_bound() const { return p_.line_buffer_depth + p_.stream_fifo_depth + 4; }
    const TpgMux& tpg_mux() const { return mux_; }
    const TestPatternGenerator& tpg() const { return tpg_; }
    DmaEngine& dma() { return dma_; }
    // BUFFER_RELEASE.release_bufN (release_buf pulse to the Buffer FSM).
    void buffer_release(unsigned side) { release_req_[side & 1] = true; }
    const DmaEngine& dma() const { return dma_; }
    const ErrorCaptureUnit& error_capture_unit() const { return ecu_; }
    // Resolve the capture ledger with the DMA outcomes available now (also
    // called by the DMA worker right after a response, M12 ordering).
    void resolve_ledger();
    unsigned cdc_fill() const { return static_cast<unsigned>(cdc_.size()); }
    unsigned cdc_max_fill() const { return cdc_max_; }
    uint64_t cdc_lost_words() const { return cdc_lost_; }
    uint64_t cycles() const { return cycles_; }

private:
    // PaEvents, called by pa_.push() inside cycle().
    void pa_beat(const PayloadBeat& b) override;
    void pa_error(PaError e, int vc, unsigned line) override;
    void pa_packet_done() override;
    void pa_frame_start(unsigned vc, uint16_t frame_number) override;
    void pa_frame_end(unsigned vc, uint16_t frame_number) override;
    void pa_gsp(uint8_t vc, uint8_t dt, uint16_t data) override;
    void pa_null_blank() override;
    void pa_vc_unsupported() override;

    struct CdcEntry {
        MergedWord w;
        uint64_t t_ps;      // write time (rxbyteclkhs edge)
        unsigned edges = 0;  // sys_clk edges seen after the write
    };

    SysParams p_;
    PaEvents* pa_ev_ = nullptr;
    SysEvents* sys_ev_ = nullptr;
    AxisSink* axis_sink_ = nullptr;
    CaptureObserver* obs_ = nullptr;
    uint32_t epoch_ = 0;
    std::function<bool()> evt_block_;
    // Ended captures not yet reported by capture_stream_end: only those still
    // resident in the stream path (a beat in the Line Buffer, Format Bridge
    // stream side or master registers, or the one a pending abort carries), so
    // at most stream_wait_bound() entries (D2a review F2).
    std::deque<uint64_t> stream_wait_;
    bool stream_resident(uint64_t seq) const;
    bool terminal_pending(uint64_t seq) const;
    void observe_stream_ends();

    std::deque<CdcEntry> cdc_;
    bool cdc_dropping_ = false, cdc_marker_pending_ = false;
    unsigned cdc_max_ = 0;
    uint64_t cdc_lost_ = 0;

    PacketAnalyzer pa_;
    ByteToPixel b2p_;
    TestPatternGenerator tpg_;
    TpgMux mux_;
    LineBuffer lb_;
    FormatBridge fb_;
    AxisMaster axis_;
    FrameContext fc_;
    ControlFsm ctl_;
    DmaEngine dma_;
    ErrorCaptureUnit ecu_;
    ErrorCaptureUnit::In ecu_in_;  // triggers of the current cycle
    bool wc_unknown_ = false;      // truncated header this cycle (D10): trigger 3 with channel unknown
    std::array<bool, 2> release_req_{};  // BUFFER_RELEASE pulses, applied at the end of the next cycle
    // Captures whose terminal is not yet reported: at most the two open slots
    // plus the ended ones waiting one cycle for the claim decision (V8 review
    // F2). Keyed by the 64-bit sequence; the DMA outcome by FRAME_ID, which
    // cannot repeat among entries this young.
    struct LedgerEntry {
        uint16_t id = 0;
        uint64_t seq = 0;          // VP observer
        bool missing_fe = false;   // VP observer: closed by the next FS
        bool dma = false;  // the DMA path took part (dma_enable at capture start)
        DmaOutcome out = DmaOutcome::None;
        bool ended = false, ctl_dropped = false;
    };
    std::deque<LedgerEntry> ledger_;

    // Per-cycle scratch filled by the PaEvents callbacks.
    const SysConfig* cfg_ = nullptr;
    uint8_t discard_ = 3;
    bool bp_valid_ = false;
    PayloadBeat bp_;
    bool fc_fs_ = false, fc_fe_ = false;
    uint8_t fc_vc_ = 0;
    CtlIn ctl_in_;

    bool stop_hold_ = false;  // C37: latched core_enable 1 -> 0 not yet processed
    bool lb_full_q_ = false;  // edge detection of IRQ 12
    bool lb_ovf_q_ = false;   // edge detection of IRQ 13
    uint64_t cycles_ = 0;
};

}  // namespace fx1::csi2
