// Migration V2 (CSR14 + MAS14): Frame Context & Metadata Capture (Block 9) and
// the Error Capture Unit (Block 11), driven cycle by cycle without SystemC.
//
//   test_fx1_csi2_capture_v14 <case>
//
// Oracles are written here from the MAS14 tables, independently of the model:
// capture pairing (Tables 6-42..6-44, B0920 rows), the metadata record layout
// (Tables 6-47..6-49), Record Builder priority and overflow (B0938-B0940),
// cur_frame_id timing (B0923), the Error Capture Unit equations (B1166, B1172,
// B1181, Tables 6-64/6-65), and the migration decisions Q1 (core_enable 1->0
// still produces one aborted record per open channel, CSR14 RD!G7 per B1556),
// Q2 (SENSOR_EXPOSURES) and D48 (disable ends a slot waiting for its lag).
#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "fx1_csi2/error_capture.h"
#include "fx1_csi2/frame_control.h"

using namespace fx1::csi2;

namespace {
int g_fail = 0;
#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_fail;                                                                       \
        }                                                                                   \
    } while (0)
#define CHECK_EQ(a, b)                                                                                     \
    do {                                                                                                   \
        const auto va_ = (a);                                                                              \
        const auto vb_ = (b);                                                                              \
        if (va_ != vb_) {                                                                                  \
            std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = 0x%llX, expected 0x%llX\n", __FILE__, __LINE__, \
                         #a, (unsigned long long)va_, (unsigned long long)vb_);                            \
            ++g_fail;                                                                                      \
        }                                                                                                  \
    } while (0)

// ---------------------------------------------------------------- oracle
// Metadata record of Table 6-48 / 6-49, built from the field values.
struct Rec {
    unsigned vc = 0;
    bool aborted = false, fnum_err = false, width_mm = false, height_mm = false, meta_ovf = false;
    uint16_t frame_id = 0;
    uint64_t ts = 0;
    uint32_t record_id = 0;
    uint16_t byte_count = 0, line_count = 0;
    uint16_t emb_words = 0;
    uint8_t emb_lines = 0, dt = 0;
    uint32_t ext0 = 0, ext1 = 0;
    std::array<uint32_t, 9> words() const {
        const uint32_t err = (aborted ? 1u : 0u) | (fnum_err ? 1u << 1 : 0u) | (width_mm ? 1u << 2 : 0u) |
                             (height_mm ? 1u << 3 : 0u) | (meta_ovf ? 1u << 4 : 0u);
        return {0x01u | (uint32_t(vc) << 8) | (err << 16),
                uint32_t(frame_id) & 0x3FFFu,
                uint32_t(ts & 0xFFFFFFFFu),
                uint32_t(ts >> 32),
                record_id,
                uint32_t(byte_count) | (uint32_t(line_count) << 16),
                uint32_t(emb_words) | (uint32_t(emb_lines) << 16) | (uint32_t(dt & 0x3F) << 24),
                ext0,
                ext1};
    }
};

// ---------------------------------------------------------------- harness
struct Sim {
    FrameContext fc;
    FcConfig cfg;
    uint64_t now = 1000;  // integer ns of the timestamp counter, +4 per cycle
    bool ready = true;    // meta_ready of the DMA
    std::vector<MetaWord> meta;          // words taken by the "DMA"
    std::vector<FcCycleOut> outs;        // per cycle
    bool drop = false;
    uint8_t drop_mask = 0;
    Sim() {
        fc.reset(true);
        cfg.core_enable = true;
        cfg.expected_width = 8;   // RAW12: 12 bytes per line
        cfg.expected_height = 2;
    }
    // One cycle with the events of `ev`, then end_cycle.
    const FcCycleOut& cycle(const std::function<void()>& ev = {}) {
        fc.begin_cycle(cfg, now, drop, drop_mask);
        drop = false;
        if (ev) ev();
        const bool pop = ready && fc.meta_valid();
        if (pop) meta.push_back(fc.meta_head());
        outs.push_back(fc.end_cycle(pop));
        now += 4;
        return outs.back();
    }
    void idle(unsigned n) {
        for (unsigned i = 0; i < n; ++i) cycle();
    }
    // One image line of `bytes` payload bytes on `vc` (RAW12 data type 0x2C), one beat per cycle.
    void line(unsigned vc, unsigned bytes, uint8_t dt = 0x2C) {
        for (unsigned off = 0; off < bytes; off += 4) {
            PayloadBeat b;
            b.vc = static_cast<uint8_t>(vc);
            b.dt = dt;
            b.sol = off == 0;
            b.eol = off + 4 >= bytes;
            const unsigned n = bytes - off >= 4 ? 4 : bytes - off;
            b.byte_en = static_cast<uint8_t>((1u << n) - 1);
            cycle([&] { fc.image_beat(b); });
        }
    }
    void emb_line(unsigned vc, const std::vector<uint8_t>& bytes) {
        for (size_t off = 0; off < bytes.size(); off += 4) {
            PayloadBeat b;
            b.vc = static_cast<uint8_t>(vc);
            b.dt = 0x12;
            b.embedded = true;
            b.sol = off == 0;
            b.eol = off + 4 >= bytes.size();
            const size_t n = bytes.size() - off >= 4 ? 4 : bytes.size() - off;
            b.byte_en = static_cast<uint8_t>((1u << n) - 1);
            for (size_t i = 0; i < n; ++i) b.bytes[i] = bytes[off + i];
            cycle([&] { fc.emb_beat(b); });
        }
    }
    const FcCycleOut& fs(unsigned vc, uint16_t n = 0) { return cycle([&] { fc.frame_start(vc, n); }); }
    const FcCycleOut& fe(unsigned vc) { return cycle([&] { fc.frame_end(vc); }); }
    // Record words (kind 0) taken so far, grouped per record.
    std::vector<std::array<uint32_t, 9>> records() const {
        std::vector<std::array<uint32_t, 9>> r;
        std::array<uint32_t, 9> cur{};
        unsigned i = 0;
        for (const auto& w : meta) {
            if (w.kind) continue;
            CHECK(i < 9);
            if (i < 9) cur[i++] = w.data;
            if (w.last) {
                CHECK_EQ(i, 9u);
                r.push_back(cur);
                i = 0;
            }
        }
        CHECK_EQ(i, 0u);
        return r;
    }
    unsigned count(bool FcCycleOut::*f) const {
        unsigned n = 0;
        for (const auto& o : outs) n += o.*f;
        return n;
    }
    unsigned ends() const {
        unsigned n = 0;
        for (const auto& o : outs) n += o.capture_end[0] + o.capture_end[1];
        return n;
    }
};

bool same(const std::array<uint32_t, 9>& a, const std::array<uint32_t, 9>& b) {
    bool ok = a == b;
    if (!ok)
        for (unsigned i = 0; i < 9; ++i)
            if (a[i] != b[i]) std::fprintf(stderr, "  word %u: 0x%08X, expected 0x%08X\n", i, a[i], b[i]);
    return ok;
}

// ---------------------------------------------------------------- cases

// SENSOR_EXPOSURES = 1: dual_vc = 0 on the sensor path; the capture ends at the
// Frame End of its only channel (CSR14 RD!G123), one record, published.
void single_exposure() {
    Sim s;
    s.cfg.record_id = 0xCAFE0001u;
    const uint64_t t_fs = s.now;
    CHECK(s.fs(0, 7).capture_start[0]);
    s.line(0, 12);
    s.line(0, 12);
    const FcCycleOut& e = s.fe(0);
    CHECK(e.capture_end[0] && !e.capture_dropped[0] && e.capture_done);
    CHECK_EQ(e.done_timestamp, t_fs);
    CHECK(e.published[0]);
    s.idle(20);
    const auto r = s.records();
    CHECK_EQ(r.size(), 1u);
    Rec x;
    x.vc = 0;
    x.frame_id = 1;
    x.ts = t_fs;
    x.record_id = 0xCAFE0001u;
    x.byte_count = 12;
    x.line_count = 2;
    x.dt = 0x2C;
    if (!r.empty()) CHECK(same(r[0], x.words()));
    // The record of a frame is the last thing the slot holds: free again.
    CHECK(!s.fc.slot_open(0) && !s.fc.slot_rec_pending(0));
}

// MAS14 literal (SENSOR_EXPOSURES = 2) with a single-VC sensor: the capture
// waits for its lag channel until the next lead Frame Start (B0962), so frame N
// ends only at FS(N+1) and the last frame never ends by itself.
void literal_single_vc() {
    Sim s;
    s.cfg.sensor_dual_vc = true;
    s.fs(0, 2);
    s.line(0, 12);
    s.line(0, 12);
    CHECK(!s.fe(0).capture_end[0]);
    s.idle(50);
    CHECK_EQ(s.ends(), 0u);
    const FcCycleOut& n1 = s.fs(0, 3);  // lead FS of frame N+1: N's slot_wait_lag cleared
    CHECK(n1.capture_start[1]);
    s.cycle();  // capture_end of slot 0 in the cycle after (wait_lag cleared at the FS)
    CHECK_EQ(s.ends(), 1u);
    CHECK(s.outs[s.outs.size() - 1].capture_end[0] || s.outs[s.outs.size() - 2].capture_end[0]);
    s.line(0, 12);
    s.fe(0);
    s.idle(50);
    CHECK_EQ(s.ends(), 1u);  // frame N+1 still waits: the last frame of a finite run
    CHECK_EQ(s.records().size(), 2u);  // one record per channel per frame, at its close
}

// Dual-VC pairing, lead VC0 and lead VC1 (vc_exposure_map), records of both
// channels carry the same frame_id and timestamp (B0950).
void dual_pairing(bool map) {
    Sim s;
    s.cfg.sensor_dual_vc = true;
    s.cfg.vc_exposure_map = map;
    const unsigned lead = map ? 1 : 0, lag = map ? 0 : 1;
    const uint64_t t = s.now;
    CHECK(s.fs(lag).capture_start[0] == false);  // a lag FS with no capture waiting: orphan
    CHECK(s.fc.orphan(lag));
    s.fe(lag);
    CHECK(s.fs(lead).capture_start[0]);
    const uint64_t t_lead = t + 8;
    s.line(lead, 12);
    s.line(lead, 12);
    CHECK(!s.fe(lead).capture_end[0]);  // waits for the lag channel
    s.fs(lag);
    CHECK(!s.fc.orphan(lag) && s.fc.channel_slot(lag) == 0);
    s.line(lag, 12);
    s.line(lag, 12);
    const FcCycleOut& e = s.fe(lag);
    CHECK(e.capture_end[0] && e.capture_done);
    CHECK_EQ(e.done_timestamp, t_lead);
    s.idle(30);
    const auto r = s.records();
    CHECK_EQ(r.size(), 2u);  // the orphan frame writes no record (B0963)
    Rec a, b;
    a.vc = lead;
    b.vc = lag;
    a.frame_id = b.frame_id = 1;
    a.ts = b.ts = t_lead;
    a.byte_count = b.byte_count = 12;
    a.line_count = b.line_count = 2;
    a.dt = b.dt = 0x2C;
    if (r.size() == 2) {
        CHECK(same(r[0], a.words()));
        CHECK(same(r[1], b.words()));
    }
}

// Short frame N still open when Long N+1 starts (B0961): the second slot; the
// Short frame keeps its identity; N ends at its Short FE; lag FS of N+1 joins
// the most recently allocated slot.
void overlap() {
    Sim s;
    s.cfg.sensor_dual_vc = true;
    s.fs(0);
    s.line(0, 12);
    s.fe(0);
    s.fs(1);                      // lag of N joins slot 0
    s.line(1, 12);
    CHECK(s.fs(0).capture_start[1]);  // Long N+1 while Short N open: slot 1
    CHECK_EQ(s.fc.cur_frame_id(1), 1u);
    s.line(1, 12);
    const FcCycleOut& e = s.fe(1);   // Short N ends capture N
    CHECK(e.capture_end[0] && !e.capture_end[1]);
    s.fe(0);
    s.fs(1);  // lag of N+1
    CHECK_EQ(s.fc.channel_slot(1), 1u);
    s.fe(1);
    s.idle(40);
    CHECK_EQ(s.ends(), 2u);
    const auto r = s.records();
    CHECK_EQ(r.size(), 4u);
    if (r.size() == 4) {  // in close order: Long N, Short N, Long N+1, Short N+1
        CHECK_EQ(r[0][1], 1u);
        CHECK_EQ(r[1][1], 1u);
        CHECK_EQ(r[1][0] >> 8 & 3u, 1u);
        CHECK_EQ(r[2][1], 2u);
        CHECK_EQ(r[3][1], 2u);
    }
}

// Lag FS lost: the capture ends at the next lead FS with its lead channel only (B0962).
void lag_lost() {
    Sim s;
    s.cfg.sensor_dual_vc = true;
    s.fs(0);
    s.fe(0);
    s.idle(5);
    CHECK_EQ(s.ends(), 0u);
    s.fs(0);
    s.idle(2);
    CHECK_EQ(s.ends(), 1u);
    CHECK_EQ(s.count(&FcCycleOut::capture_done), 1u);
}

// Both slots in use at a lead FS: the lead channel is an orphan (B0968); frame_id wraps 16383 -> 1.
void slots_full_and_wrap() {
    Sim s;
    s.cfg.sensor_dual_vc = true;
    s.fc.debug_set_frame_id_counter(16382);
    s.fs(0);  // 16383, slot 0, waits for lag
    s.fs(1);  // lag joins
    s.fs(0);  // new lead: frame_id 1 (0 skipped), slot 1; slot 0 still has VC1 open
    CHECK_EQ(s.fc.slot_frame_id(0), 16383u);
    CHECK_EQ(s.fc.slot_frame_id(1), 1u);
    // Slot 0: VC1 still open; slot 1: VC0 open. A third lead FS (VC0 re-opens):
    // its own slot 1 ... first close VC0 of slot 1 by its sync close.
    const FcCycleOut& o = s.fs(0);  // sync close of VC0 (slot 1); slot 0 busy (VC1), slot 1 busy (wait lag cleared, rec pending)
    CHECK(!o.capture_start[0] && !o.capture_start[1]);
    CHECK(s.fc.orphan(0));
}

// core_enable 1 -> 0 (migration Q1 + D48): one aborted record per channel with
// an open frame in a capture; every open slot ends dropped, also one waiting
// for its lag channel; slot 1 one cycle after slot 0.
void disable_records() {
    Sim s;
    s.cfg.sensor_dual_vc = true;
    s.fs(0);
    s.line(0, 12);
    s.fe(0);
    s.fs(1);  // capture 1: VC1 open
    s.fs(0);  // capture 2: VC0 open, waiting for its lag
    s.line(0, 12);
    s.cfg.core_enable = false;
    const FcCycleOut& a = s.cycle();
    const FcCycleOut& b = s.cycle();
    CHECK((a.capture_end[0] && a.capture_dropped[0]) || (a.capture_end[1] && a.capture_dropped[1]));
    CHECK((b.capture_end[0] && b.capture_dropped[0]) || (b.capture_end[1] && b.capture_dropped[1]));
    CHECK(!(a.capture_end[0] && a.capture_end[1]));
    CHECK_EQ(s.count(&FcCycleOut::capture_done), 0u);
    s.idle(60);
    CHECK_EQ(s.ends(), 2u);
    CHECK(s.fc.orphan(0) && s.fc.orphan(1));
    const auto r = s.records();
    // VC0 of capture 1 (normal close, aborted clear), then VC1 of capture 1 and
    // VC0 of capture 2 queued at the disable, aborted set.
    CHECK_EQ(r.size(), 3u);
    if (r.size() == 3) {
        CHECK_EQ(r[0][0] >> 16 & 1u, 0u);
        // The two disable records are queued in the same cycle; their order is
        // not specified: identify them by channel.
        const auto& v0 = (r[1][0] >> 8 & 3u) == 0 ? r[1] : r[2];
        const auto& v1 = (r[1][0] >> 8 & 3u) == 0 ? r[2] : r[1];
        CHECK_EQ(v0[0] >> 8 & 3u, 0u);
        CHECK_EQ(v1[0] >> 8 & 3u, 1u);
        CHECK_EQ(v0[0] >> 16 & 1u, 1u);  // aborted
        CHECK_EQ(v1[0] >> 16 & 1u, 1u);
        CHECK_EQ(v0[1], 2u);             // capture 2
        CHECK_EQ(v1[1], 1u);             // capture 1
        CHECK_EQ(v0[5], 12u | (1u << 16));  // geometry so far: one line of 12 bytes
        CHECK_EQ(v1[5], 0u);
    }
    // No frame event is taken while the core is disabled; re-enable: a new capture.
    s.fs(0);
    CHECK_EQ(s.outs.back().capture_start[0] + s.outs.back().capture_start[1], 0);
    s.cfg.core_enable = true;
    const FcCycleOut& n = s.fs(0);
    CHECK(n.capture_start[0] || n.capture_start[1]);
}

// Full record content: frame number error, width and height mismatch, embedded
// counters and extraction, record id; a drop after one channel closed (B0967).
void record_content() {
    Sim s;
    s.cfg.fnum_check_en = true;
    s.cfg.metadata_capture_en = true;
    s.cfg.emb_extract_en = true;
    s.cfg.emb_cfg = {(0u << 24) | (2u << 8) | 2u, (1u << 24) | (0u << 8) | 4u};  // line 0 off 2 len 2; line 1 off 0 len 4
    s.cfg.record_id = 0x11223344u;
    s.fs(0, 5);
    s.fe(0);
    s.idle(30);
    const uint64_t t = s.now;
    s.fs(0, 9);  // frame number 9 after 5: fnum_err
    s.emb_line(0, {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5});
    s.emb_line(0, {0xB0, 0xB1, 0xB2, 0xB3, 0xB4});
    s.line(0, 12);
    s.line(0, 16);  // wrong width (expected 12), 3 lines vs expected 2
    s.line(0, 16);
    s.fe(0);
    s.idle(40);
    const auto r = s.records();
    CHECK_EQ(r.size(), 2u);
    Rec x;
    x.vc = 0;
    x.fnum_err = true;
    x.width_mm = true;
    x.height_mm = true;
    x.frame_id = 2;
    x.ts = t;
    x.record_id = 0x11223344u;
    x.byte_count = 16;
    x.line_count = 3;
    x.dt = 0x2C;
    x.emb_words = 4;  // 2 + 2 beats
    x.emb_lines = 2;
    x.ext0 = 0xA2u | (0xA3u << 8);                         // right-aligned, first byte in 7:0
    x.ext1 = 0xB0u | (0xB1u << 8) | (0xB2u << 16) | (0xB3u << 24);
    if (r.size() == 2) CHECK(same(r[1], x.words()));
    // Payload words were forwarded unchanged, with meta_sof on the first word of the frame.
    unsigned payload = 0, sof = 0;
    for (const auto& w : s.meta)
        if (w.kind) {
            ++payload;
            sof += w.sof;
        }
    CHECK_EQ(payload, 4u);
    CHECK_EQ(sof, 1u);
    // The frame number error is not a drop and the frame is published.
    CHECK_EQ(s.count(&FcCycleOut::capture_done), 2u);
}

// DMA stalled: payload words are lost on a full staging FIFO and set
// meta_overflow and ovf_frame; record words are never lost (B0939, B0973).
void meta_overflow() {
    Sim s;
    s.cfg.metadata_capture_en = true;
    s.ready = false;
    s.fs(0);
    std::vector<uint8_t> big(4 * 30, 0x5A);  // 30 payload words, FIFO 16
    s.emb_line(0, big);
    CHECK(s.fc.meta_overflow_sticky());
    unsigned ovf = 0;
    for (const auto& o : s.outs) ovf += o.meta_overflow;
    CHECK_EQ(ovf, 30u - FrameContext::kMetaFifoDepth);
    s.fe(0);
    s.idle(5);
    s.ready = true;
    s.idle(60);
    const auto r = s.records();
    CHECK_EQ(r.size(), 1u);
    // err_summary: meta_overflow, and height_mismatch (no image line, expected 2).
    if (!r.empty()) CHECK_EQ(r[0][0] >> 16 & 0x1Fu, (1u << 4) | (1u << 3));
    // emb_word_count counts the words forwarded to DDR (CSR14 RD!G168, V8):
    // the 16 that entered the staging FIFO, not the 30 the sensor sent.
    if (!r.empty()) CHECK_EQ(r[0][6] & 0xFFFFu, FrameContext::kMetaFifoDepth);
    unsigned payload = 0;
    for (const auto& w : s.meta) payload += w.kind;
    CHECK_EQ(payload, FrameContext::kMetaFifoDepth);
}

// V8 review F1 (VP disposition D73, OQ15): a record waits for the staging FIFO
// while the next frame of the same channel closes. Frame A forwards 16 embedded
// words (the FIFO is full, the DMA stalled), so its record cannot be written at
// its Frame End. `taken` words are then taken by the DMA, which stalls again:
// 0 = record A not started (the reviewer's case), 3 = the Record Builder writes
// three words of record A into the three free places and stalls in the middle
// of it. Frame B (other geometry, no embedded data) closes on the same channel;
// then the DMA takes everything. Each record must carry its own capture's
// fields, word by word. `literal`: SENSOR_EXPOSURES = 2 (MAS literal profile).
void bank_lifetime(bool literal, unsigned taken_before_b) {
    Sim s;
    s.cfg.metadata_capture_en = true;
    s.cfg.sensor_dual_vc = literal;
    s.cfg.expected_height = 2;
    s.ready = false;
    const uint64_t ta = s.now;
    s.fs(0, 1);
    s.emb_line(0, std::vector<uint8_t>(4 * FrameContext::kMetaFifoDepth, 0x5A));  // fills the staging FIFO
    s.line(0, 12);   // one line, expected 2: height mismatch
    s.fe(0);         // record A queued, cannot enter the full FIFO
    s.idle(3);
    for (unsigned k = 0; k < taken_before_b; ++k) {  // one word per cycle, then stalled again
        s.ready = true;
        s.cycle();
        s.ready = false;
    }
    s.idle(5);  // the Record Builder fills the free places with record A words, stalls
    CHECK_EQ(s.meta.size(), taken_before_b);
    for (const auto& w : s.meta) CHECK(w.kind);  // payload only taken so far
    const uint64_t tb = s.now;
    s.fs(0, 2);
    s.line(0, 16);   // width mismatch (expected 12)
    s.line(0, 16);
    s.fe(0);         // record B queued while record A is pending / half written
    s.idle(5);
    s.ready = true;
    s.idle(80);
    const auto r = s.records();
    CHECK_EQ(r.size(), 2u);
    Rec a;
    a.frame_id = 1;
    a.ts = ta;
    a.byte_count = 12;
    a.line_count = 1;
    a.height_mm = true;
    a.dt = 0x2C;
    a.emb_words = FrameContext::kMetaFifoDepth;
    a.emb_lines = 1;
    Rec b;
    b.frame_id = 2;
    b.ts = tb;
    b.byte_count = 16;
    b.line_count = 2;
    b.width_mm = true;
    b.dt = 0x2C;
    if (r.size() == 2) {
        CHECK(same(r[0], a.words()));
        CHECK(same(r[1], b.words()));
    }
    unsigned payload = 0;
    for (const auto& w : s.meta) payload += w.kind;
    CHECK_EQ(payload, FrameContext::kMetaFifoDepth);  // nothing lost, nothing added
    CHECK(!s.fc.meta_overflow_sticky());
}

// Payload has priority on the staging FIFO: a record word is written only in a
// cycle without a payload beat (B0939).
void record_vs_payload() {
    Sim s;
    s.cfg.metadata_capture_en = true;
    s.cfg.sensor_dual_vc = true;
    s.fs(0);
    s.fe(0);       // record of VC0 queued
    s.fs(1);       // lag
    std::vector<uint8_t> e(4 * 12, 0x33);
    s.emb_line(1, e);  // 12 payload cycles back to back
    s.idle(40);
    // Order taken by the DMA: the record words of VC0 cannot interleave inside
    // the payload burst except in cycles without a payload beat.
    bool in_payload = false;
    unsigned rec_inside = 0;
    for (size_t i = 0; i < s.meta.size(); ++i) {
        if (s.meta[i].kind) in_payload = !s.meta[i].last;
        else if (in_payload) ++rec_inside;
    }
    CHECK_EQ(rec_inside, 0u);
    CHECK_EQ(s.records().size(), 1u);
}

// cur_frame_id changes in the cycle after ev_fs (B0923, G37).
void cur_frame_id_timing() {
    Sim s;
    s.fs(0);
    CHECK_EQ(s.fc.cur_frame_id(0), 1u);  // read after end_cycle: visible from the next cycle
    Sim t;
    t.cycle([&] {
        t.fc.frame_start(0, 0);
        CHECK_EQ(t.fc.cur_frame_id(0), 0u);  // within the FS cycle: still the old value
        CHECK_EQ(t.fc.frame_id_now(0), 1u);
    });
}

// TPG frame: identity and record as for a sensor frame, zero geometry (B0950, B0971).
void tpg_record() {
    Sim s;
    s.cfg.active_sel = true;
    s.fs(0);
    s.fe(0);
    s.idle(30);
    const auto r = s.records();
    CHECK_EQ(r.size(), 1u);
    if (!r.empty()) {
        CHECK_EQ(r[0][5], 0u);
        CHECK_EQ(r[0][6], 0u);
    }
    CHECK(!s.outs[1].published[0]);
}

// ---------------------------------------------------------------- Error Capture Unit

using E = ErrorCaptureUnit;
E::In ein(std::array<uint16_t, 2> fid, unsigned trigger = E::kTriggers, unsigned vc = 0, uint16_t line = 0) {
    E::In i;
    i.cur_frame_id = fid;
    i.cur_line = {line, line};
    i.err_vc = vc;
    if (trigger < E::kTriggers) i.trg[trigger] = true;
    return i;
}
uint32_t ec(unsigned fvc, uint16_t fid, uint16_t line) { return (uint32_t(fvc) << 30) | (uint32_t(fid) << 16) | line; }

void ecu_unit() {
    E u;
    u.reset(true);
    // Nothing recorded with frame_id 0 (no capture).
    CHECK(!u.clock(ein({0, 0}, E::kCrc)));
    CHECK_EQ(u.error_capture(), 0u);
    // Capture 5 opens on VC0: CRC at line 3 recorded; a later CRC of the same capture is not.
    CHECK(u.clock(ein({5, 0}, E::kCrc, 0, 3)));
    CHECK_EQ(u.error_capture(), ec(0, 5, 3));
    CHECK(!u.clock(ein({5, 0}, E::kCrc, 0, 4)));
    CHECK(!u.arm_new() && !u.arm_prev());  // HELD
    // Capture 6 opens: ARM_NEW; the Short VC1 of 5 still open: its error is old
    // and capture 5 already has one -> not recorded.
    CHECK(!u.clock(ein({6, 5})));
    CHECK(u.arm_new() && !u.arm_prev());
    CHECK(!u.clock(ein({6, 5}, E::kWc, 1, 1)));
    // Unknown channel: newest capture, fault_vc 11, line 0xFFFF.
    CHECK(u.clock(ein({6, 5}, E::kEcc2)));
    CHECK_EQ(u.error_capture(), ec(3, 6, 0xFFFF));
    // Two new captures without errors: ARM_BOTH; an error of the previous then
    // of the newest; newest wins in the same cycle.
    CHECK(!u.clock(ein({7, 6})));
    CHECK(!u.clock(ein({8, 7})));
    CHECK(u.arm_new() && u.arm_prev());
    E::In both = ein({8, 7}, E::kCrc, 1, 9);  // VC1 names capture 7 (previous)
    both.trg[E::kEcc2] = true;                // unknown -> newest (8)
    CHECK(u.clock(both));
    CHECK_EQ(u.error_capture(), ec(3, 8, 0xFFFF));  // newest capture first
    // Previous capture still armed? No: a record clears arm_prev too (B1181).
    CHECK(!u.arm_prev());
    // Lowest IRQ bit wins among triggers of one capture: frame sync (bit 1) over CRC (bit 4).
    CHECK(!u.clock(ein({9, 8})));
    E::In two = ein({9, 8}, E::kCrc, 0, 2);
    two.trg[E::kFrameSync] = true;
    CHECK(u.clock(two));
    CHECK_EQ(u.error_capture(), ec(0, 9, 2));
    // A new capture in the cycle of a trigger is taken into account first (B1195).
    CHECK(u.clock(ein({10, 8}, E::kCrc, 0, 1)));
    CHECK_EQ(u.error_capture(), ec(0, 10, 1));
    // soft_reset: register 0, ARM_NEW, newest/prev 0; fid_q kept, so the
    // capture still named by the channels is not taken as new.
    u.reset(false);
    CHECK_EQ(u.error_capture(), 0u);
    CHECK(!u.clock(ein({10, 8})));
    CHECK_EQ(u.newest_fid(), 0u);
    CHECK(!u.clock(ein({10, 8}, E::kCrc, 0, 1)));  // frame 10 is not the newest (0): not recorded
    CHECK(u.clock(ein({11, 8}, E::kCrc, 0, 1)));   // a capture opened after the reset is
}
}  // namespace

int main(int argc, char** argv) {
    const std::string which = argc > 1 ? argv[1] : "";
    const std::map<std::string, std::function<void()>> cases = {
        {"single_exposure", single_exposure},
        {"literal_single_vc", literal_single_vc},
        {"dual_lead0", [] { dual_pairing(false); }},
        {"dual_lead1", [] { dual_pairing(true); }},
        {"overlap", overlap},
        {"lag_lost", lag_lost},
        {"slots_full_wrap", slots_full_and_wrap},
        {"disable_records", disable_records},
        {"record_content", record_content},
        {"meta_overflow", meta_overflow},
        {"record_vs_payload", record_vs_payload},
        {"cur_frame_id_timing", cur_frame_id_timing},
        {"tpg_record", tpg_record},
        {"ecu_unit", ecu_unit},
        {"bank_lifetime", [] { bank_lifetime(false, 0); bank_lifetime(false, 3); }},
        {"bank_lifetime_literal", [] { bank_lifetime(true, 0); bank_lifetime(true, 3); }},
    };
    const auto it = cases.find(which);
    if (it == cases.end()) {
        std::fprintf(stderr, "unknown case '%s'\n", which.c_str());
        return 2;
    }
    it->second();
    std::printf("%s: %s\n", which.c_str(), g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
