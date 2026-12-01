// M4a unit tests of the DMA RAW path without SystemC: SysDatapath fed with
// merged words, its DMA engine served by a worker model writing into a memory
// image with sentinel bytes. Oracles: the BFM packer and the source pixels for
// the bytes, the layout rules of spec_decisions M01-M12 for the addresses.
//
//   test_fx1_csi2_dma <case>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "fx1_csi2/axis_monitor.h"
#include "fx1_csi2/sys_datapath.h"
#include "fx1_csi2_bfm/csi2_packet.h"

using namespace fx1::csi2;
namespace bfm = fx1::csi2::bfm;
using Bytes = std::vector<uint8_t>;
using Pixels = std::vector<uint16_t>;

namespace {
int g_fail = 0;
#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_fail;                                                                       \
        }                                                                                   \
    } while (0)
#define CHECK_EQ(a, b)                                                                                       \
    do {                                                                                                     \
        const auto va_ = (a);                                                                                \
        const auto vb_ = (b);                                                                                \
        if (!(va_ == vb_)) {                                                                                 \
            std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = 0x%llx, expected 0x%llx\n", __FILE__, __LINE__, #a, \
                         (unsigned long long)va_, (unsigned long long)vb_);                                  \
            ++g_fail;                                                                                        \
        }                                                                                                    \
    } while (0)

constexpr uint64_t kDdr = 0x80000000ull;
constexpr size_t kDdrSize = 1u << 22;  // 4 MiB window of the memory model
constexpr uint8_t kSentinel = 0xA5;

Pixels px_line(unsigned width, bool raw10, unsigned seed) {
    Pixels p(width);
    for (unsigned x = 0; x < width; ++x) p[x] = static_cast<uint16_t>((x * 29 + seed * 113 + 7) & (raw10 ? 0x3FF : 0xFFF));
    return p;
}
Bytes pack(const Pixels& p, bool raw10) { return raw10 ? bfm::pack_raw10(p) : bfm::pack_raw12(p); }
Bytes raw16(const Pixels& p) {
    Bytes b;
    for (uint16_t v : p) {
        b.push_back(static_cast<uint8_t>(v));
        b.push_back(static_cast<uint8_t>(v >> 8));
    }
    return b;
}

struct Harness : SysEvents, PaEvents, DmaEvents {
    SysDatapath dp;
    SysConfig cfg;
    uint64_t period_ps = 4000, word_ps = 10000, now = 0, next_word = 0;
    std::deque<std::pair<uint64_t, MergedWord>> pending;
    // memory and worker
    Bytes mem = Bytes(kDdrSize, kSentinel);
    unsigned mem_latency = 10;  // sys_clk cycles per burst after its beats
    bool worker_busy = false;  // any write in flight
    unsigned lanes = 1;        // writes the target accepts at once (the DMA limits them to MAX_OUTSTANDING)
    std::function<unsigned(const DmaCmd&)> extra_latency;  // per write, in cycles (responses may reorder)
    std::vector<std::pair<uint64_t, DmaCmd>> flight;        // {done cycle, write}
    unsigned max_flight = 0;
    std::vector<std::pair<uint8_t, uint64_t>> resp_order;   // {awid, addr} in response order
    DmaCmd cur;
    std::vector<DmaCmd> log;  // issued writes (SKIPs are not logged)
    std::function<uint8_t(const DmaCmd&)> respond;  // BRESP override (M4b)
    // register side
    BufState buf[2] = {BufState::HwOwned, BufState::HwOwned};
    uint16_t frame_id[2] = {0, 0}, last_valid[2] = {0, 0};
    unsigned active = 0;
    bool busy = false;
    std::vector<std::string> trace;  // ordered register / event log
    unsigned done_ok = 0, done_err = 0, ovf = 0, axi_err = 0, delivered = 0, dropped = 0, crc = 0;

    Harness() : dp(SysParams{}) {
        dp.set_sys_events(this);
        dp.set_pa_events(this);
        dp.dma().set_events(this);
        cfg.core_enable = true;
        cfg.fb.axis_enable = false;  // DDR-only milestone (D02)
        cfg.fb.dma_enable = true;
        cfg.dma.enable = cfg.dma.start = true;
        // Layout 2 x (R + M) per buffer (MAS14 Table 6-74): R = 512 KiB, M = 0x80.
        cfg.dma.base = {uint32_t(kDdr), uint32_t(kDdr + 0x200000)};
        cfg.dma.size = 0x80000;
        cfg.dma.meta_area_size = 0x80;
        cfg.dma.max_burst_len = 255;
        dp.reset(true);
    }
    void set_layout(unsigned bytes_per_line, unsigned padding) {
        cfg.dma.bytes_per_line = static_cast<uint16_t>(bytes_per_line);
        cfg.dma.line_padding = static_cast<uint8_t>(padding);
    }
    // SysEvents
    void sys_line_buffer_full() override {}
    void sys_line_buffer_overflow() override {}
    void sys_cdc_overflow() override {}
    void sys_frame_dropped() override {
        ++dropped;
        trace.push_back("dropped");
    }
    // frame_received at capture_end (migration D02): delivered on the stream
    // path; precedes the DMA buffer completion, which waits for capture_end.
    uint64_t last_ts = 0;
    void sys_capture_end(uint16_t, bool d, uint64_t ts) override {
        if (!d) return;
        last_ts = ts;
        ++delivered;
        trace.push_back("delivered");
    }
    void sys_error_capture(uint32_t) override {}
    void sys_meta_overflow() override {}
    void sys_published(unsigned, const FrameInfo&) override {}
    void sys_resolution_mismatch(unsigned) override {}
    void sys_err_wc_align() override {}
    void sys_fmtbridge_overflow() override {}
    void sys_frame_num_err(unsigned) override {}
    // PaEvents
    void pa_beat(const PayloadBeat&) override {}
    void pa_error(PaError e, int, unsigned) override { crc += e == PaError::Crc; }
    void pa_packet_done() override {}
    void pa_frame_start(unsigned, uint16_t) override {}
    void pa_frame_end(unsigned, uint16_t) override {}
    void pa_gsp(uint8_t, uint8_t, uint16_t) override {}
    void pa_null_blank() override {}
    void pa_vc_unsupported() override {}
    // DmaEvents
    void dma_set_buffer(unsigned s, BufState st, uint16_t fid) override {
        // M12 / B1382: a buffer is handed to software only after its last response.
        if (st != BufState::HwOwned)
            for (const auto& f : flight)
                if (f.second.buf == (s & 1)) ++done_with_write_in_flight;
        buf[s & 1] = st;
        if (fid) frame_id[s & 1] = fid;
        trace.push_back("buf" + std::to_string(s) + "=" + std::to_string(int(st)));
    }
    void dma_set_last_valid_line(unsigned s, uint16_t l) override {
        last_valid[s & 1] = l;
        trace.push_back("lvl" + std::to_string(s));
    }
    void dma_set_active_buffer(unsigned s) override { active = s; }
    void dma_busy(bool b) override { busy = b; }
    unsigned done_with_write_in_flight = 0;
    void dma_buf_done(bool ok, uint32_t) override {
        (ok ? done_ok : done_err)++;
        (void)0;
        trace.push_back(ok ? "done_ok" : "done_err");
    }
    void dma_overflow(uint32_t) override { ++ovf; }
    void dma_axi_error(uint8_t, uint8_t, uint32_t, uint32_t) override { ++axi_err; }

    // BUFFER_RELEASE: a release_buf pulse to the Buffer FSM, applied at the next cycle.
    void release(unsigned s) {
        if (buf[s] != BufState::HwOwned) {
            dp.buffer_release(s);
            step();
        }
    }
    void burst(const Bytes& pkt, unsigned gap = 8) {
        if (next_word < now) next_word = now;
        for (size_t i = 0; i < pkt.size(); i += 4) {
            MergedWord w;
            const size_t n = std::min<size_t>(4, pkt.size() - i);
            for (size_t k = 0; k < n; ++k) w.data |= uint32_t(pkt[i + k]) << (8 * k);
            w.byte_valid = static_cast<uint8_t>((1u << n) - 1);
            w.sob = i == 0;
            w.eob = i + 4 >= pkt.size();
            pending.push_back({next_word, w});
            next_word += word_ps;
        }
        next_word += gap * word_ps;
    }
    // Worker model of the AXI Engine's target: up to `lanes` writes at once,
    // each done `beats + mem_latency + extra_latency` cycles after it is taken;
    // writes the memory image, byte enables applied, on an OKAY response. A
    // SKIP is consumed at once.
    void worker_step(uint64_t cycle) {
        for (size_t i = 0; i < flight.size();) {
            if (cycle < flight[i].first) {
                ++i;
                continue;
            }
            const DmaCmd c = flight[i].second;
            flight.erase(flight.begin() + static_cast<long>(i));
            const bool in_window = c.addr >= kDdr && c.addr + c.data.size() <= kDdr + kDdrSize;
            const uint8_t resp = respond ? respond(c) : (in_window ? 0 : 3);  // DECERR outside the model
            if (resp == 0 && in_window)
                for (size_t k = 0; k < c.data.size(); ++k)
                    if (c.strb[k]) mem[c.addr - kDdr + k] = c.data[k];
            resp_order.push_back({c.awid(), c.addr});
            dp.dma().complete(c, resp);
            dp.resolve_ledger();
        }
        while (flight.size() < lanes && dp.dma().take_cmd(cur)) {
            if (cur.skip) continue;
            flight.push_back({cycle + cur.beats + mem_latency + (extra_latency ? extra_latency(cur) : 0), cur});
            log.push_back(cur);
            max_flight = std::max<unsigned>(max_flight, static_cast<unsigned>(flight.size()));
        }
        worker_busy = !flight.empty();
    }
    uint64_t cycles = 0;
    void step() {
        now += period_ps;
        ++cycles;
        while (!pending.empty() && pending.front().first < now) {
            dp.cdc_push(pending.front().second, pending.front().first);
            pending.pop_front();
        }
        dp.cycle(cfg, now, now / 1000);
        worker_step(cycles);
    }
    void run_idle(uint64_t n) {
        for (uint64_t i = 0; i < n; ++i) step();
    }
    bool settle(uint64_t max = 5000000) {
        for (uint64_t i = 0; i < max; ++i) {
            if (pending.empty() && dp.quiescent(cfg) && !worker_busy && !dp.dma().cmd_ready() && !dp.dma().busy())
                return true;
            step();
        }
        return false;
    }
    std::vector<Pixels> frame(unsigned w, unsigned h, bool raw10, uint16_t fnum = 1, unsigned seed = 0,
                              std::function<void(unsigned, Bytes&)> mod = nullptr) {
        std::vector<Pixels> px;
        burst(bfm::short_packet(0, bfm::DT_FS, fnum));
        for (unsigned y = 0; y < h; ++y) {
            px.push_back(px_line(w, raw10, seed + y));
            Bytes pkt = bfm::long_packet(0, raw10 ? bfm::DT_RAW10 : bfm::DT_RAW12, pack(px.back(), raw10));
            if (mod) mod(y, pkt);
            burst(pkt);
        }
        burst(bfm::short_packet(0, bfm::DT_FE, fnum));
        return px;
    }
    Bytes read(uint64_t addr, size_t n) const { return Bytes(mem.begin() + (addr - kDdr), mem.begin() + (addr - kDdr) + n); }
    bool untouched(uint64_t addr, size_t n) const {
        for (size_t i = 0; i < n; ++i)
            if (mem[addr - kDdr + i] != kSentinel) return false;
        return true;
    }
    // The whole side: each line exact at base + n * stride, padding and the
    // rest of the side untouched.
    bool side_holds(unsigned side, const std::vector<Bytes>& lines, unsigned stride) const {
        const uint64_t base = cfg.dma.base[side];
        uint64_t end = base;
        bool ok = true;
        for (size_t n = 0; n < lines.size(); ++n) {
            const uint64_t a = base + n * stride;
            ok &= read(a, lines[n].size()) == lines[n];
            ok &= untouched(a + lines[n].size(), stride - lines[n].size());
            end = a + stride;
        }
        ok &= untouched(end, base + cfg.dma.size - end);
        return ok;
    }
};

std::vector<Bytes> packed_lines(const std::vector<Pixels>& px, bool raw10) {
    std::vector<Bytes> v;
    for (const auto& p : px) v.push_back(pack(p, raw10));
    return v;
}

// ---------------------------------------------------------------- cases

void dma_frame(bool raw10, bool to_raw16) {
    Harness h;
    const unsigned w = 100;  // RAW10: 125 bytes, RAW12: 150 bytes, RAW16: 200 bytes per line
    h.cfg.fb.dma_raw16 = to_raw16;
    const unsigned bpl = to_raw16 ? 2 * w : raw10 ? w * 5 / 4 : w * 3 / 2;
    const unsigned stride = (bpl + 7 + 24) & ~7u;  // padding to a multiple of 8, plus 24 bytes
    h.set_layout(bpl, stride - bpl);
    const auto px = h.frame(w, 6, raw10);
    CHECK(h.settle());  // the sensor stops after FE: completion without a next FS
    std::vector<Bytes> lines;
    for (const auto& p : px) lines.push_back(to_raw16 ? raw16(p) : pack(p, raw10));
    CHECK(h.side_holds(0, lines, stride));
    CHECK(h.untouched(h.cfg.dma.base[1], 0x1000));
    CHECK(h.buf[0] == BufState::SwOwnedValid && h.buf[1] == BufState::HwOwned);
    CHECK_EQ(h.frame_id[0], 1u);
    CHECK_EQ(h.done_ok, 1u);
    CHECK_EQ(h.delivered, 1u);
    CHECK_EQ(h.dropped, 0u);
    CHECK(!h.busy);
    // M12: ownership before the event. frame_received comes at capture_end,
    // which the buffer completion waits for (MAS14 B1382, migration D02).
    const auto it = std::find(h.trace.begin(), h.trace.end(), "buf0=1");
    const auto del = std::find(h.trace.begin(), h.trace.end(), "delivered");
    CHECK(it != h.trace.end() && it + 1 != h.trace.end() && *(it + 1) == "done_ok");
    CHECK(del != h.trace.end() && del < it);
    CHECK_EQ(h.done_with_write_in_flight, 0u);
    // Bursts: INCR within one line, never across 4 KiB, 8-byte aligned start.
    unsigned raw_writes = 0, meta_writes = 0;
    for (const auto& b : h.log) {
        if (b.meta) {  // the metadata record of the frame: AXI ID {1, buffer}
            ++meta_writes;
            CHECK_EQ(b.awid(), 2u);
            continue;
        }
        ++raw_writes;
        size_t n = 0;  // bytes enabled: a prefix of the burst (only the last beat partial)
        for (size_t i = 0; i < b.strb.size(); ++i) {
            if (b.strb[i]) ++n;
            else CHECK(i >= b.strb.size() - 8);
        }
        const uint64_t off = b.addr - h.cfg.dma.base[0];
        CHECK_EQ(off / stride, (off + n - 1) / stride);
        CHECK((off % stride) + n <= bpl);
        CHECK_EQ(b.addr % 8, 0u);
        CHECK((b.addr & ~0xFFFull) == ((b.addr + n - 1) & ~0xFFFull));
        CHECK(n <= 8u * b.beats && n > 8u * (b.beats - 1));
        CHECK_EQ(b.awid(), 0u);
    }
    CHECK(raw_writes >= 6);
    CHECK_EQ(meta_writes, 1u);
}

void dma_bursts() {
    // max_burst_len = beats - 1 (D03): 0 -> single beats, 1 -> 2 beats, 255 -> one burst per line;
    // a base 16 bytes below a 4 KiB boundary splits the first line there.
    for (unsigned mbl : {0u, 1u, 255u}) {
        Harness h;
        h.mem_latency = 2;  // single-beat bursts need a fast target to keep up with 4 lanes
        h.cfg.dma.max_burst_len = static_cast<uint8_t>(mbl);
        h.cfg.dma.base[0] = uint32_t(kDdr + 0x1000 - 16);
        h.set_layout(800, 0);  // 640 px RAW10
        const auto px = h.frame(640, 2, true);
        CHECK(h.settle());
        CHECK(h.side_holds(0, packed_lines(px, true), 800));
        unsigned max_beats = 0, raw = 0;
        std::vector<DmaCmd> meta;
        for (const auto& b : h.log) {
            CHECK(b.beats <= mbl + 1);
            CHECK((b.addr & ~0xFFFull) == ((b.addr + b.data.size() - 1) & ~0xFFFull));
            if (b.meta) {
                meta.push_back(b);
                continue;
            }
            ++raw;
            max_beats = std::max(max_beats, b.beats);
        }
        CHECK_EQ(max_beats, mbl == 255 ? 100u : mbl + 1);  // 800 bytes = 100 beats per line
        CHECK_EQ(h.log.front().beats, std::min(mbl + 1, 2u));
        CHECK_EQ(h.log.front().addr, kDdr + 0x1000 - 16);
        if (mbl == 255) CHECK_EQ(raw, 3u);  // 2 + 98 beats on line 0, 100 on line 1
        // The record at B + 2R lies 16 bytes below a 4 KiB boundary too: it is
        // split there into 2 + 3 beats (migration Q5), or at the burst limit.
        unsigned rec_beats = 0;
        for (const auto& m : meta) rec_beats += m.beats;
        CHECK_EQ(rec_beats, 5u);
        if (mbl == 255) {
            CHECK_EQ(meta.size(), 2u);
            if (meta.size() == 2) CHECK(meta[0].beats == 2 && meta[1].beats == 3 && meta[1].addr == meta[0].addr + 16);
        }
    }
}

void dma_pingpong() {
    // M11: alternate sides; both SW-owned -> the capture is dropped and nothing
    // is overwritten; a released side is used again.
    Harness h;
    h.set_layout(40, 0);
    std::vector<std::vector<Bytes>> f;
    for (unsigned i = 0; i < 3; ++i) {
        f.push_back(packed_lines(h.frame(32, 4, true, uint16_t(i + 1), 10 * i), true));
        CHECK(h.settle());
    }
    CHECK(h.side_holds(0, f[0], 40));
    CHECK(h.side_holds(1, f[1], 40));
    CHECK(h.buf[0] == BufState::SwOwnedValid && h.buf[1] == BufState::SwOwnedValid);
    CHECK_EQ(h.frame_id[0], 1u);
    CHECK_EQ(h.frame_id[1], 2u);
    // Third capture: no free side, dma_drop. With stream_follow_dma_drop = 0 it
    // is still delivered on the stream path: frame_received and frame_dropped
    // both (CSR14 RD!G87/G123, migration D02/D03).
    CHECK_EQ(h.delivered, 3u);
    CHECK_EQ(h.dropped, 1u);
    CHECK_EQ(h.done_ok, 2u);
    h.release(0);
    f.push_back(packed_lines(h.frame(32, 4, true, 4, 30), true));
    CHECK(h.settle());
    CHECK(h.side_holds(0, f[3], 40));
    CHECK(h.side_holds(1, f[1], 40));  // side 1 untouched while software owns it
    CHECK_EQ(h.frame_id[0], 4u);
    CHECK_EQ(h.delivered, 4u);
    // Release both: the next claim takes the side after the last completed (0) -> 1.
    h.release(0);
    h.release(1);
    f.push_back(packed_lines(h.frame(32, 4, true, 5, 40), true));
    CHECK(h.settle());
    CHECK(h.side_holds(1, f[4], 40));
    CHECK_EQ(h.active, 1u);
}

void dma_layout() {
    // M03: a line longer than bytes_per_line -> layout fault; M07 policy 1
    // releases with error, policy 0 rewinds. A shorter line is not a DMA error.
    for (bool release : {true, false}) {
        Harness h;
        h.cfg.dma.err_policy_release = release;
        h.set_layout(40, 0);  // 32 px RAW10 = 40 bytes
        const auto good = packed_lines(h.frame(32, 2, true), true);
        CHECK(h.settle());
        h.release(0);
        h.frame(48, 3, true, 2, 5);  // 60-byte lines: the first line is already too long
        CHECK(h.settle());
        CHECK_EQ(h.ovf, 1u);
        if (release) {
            CHECK(h.buf[1] == BufState::SwOwnedError);
            CHECK_EQ(h.last_valid[1], 0xFFFFu);  // no line completed
            CHECK_EQ(h.done_err, 1u);
            CHECK_EQ(h.delivered, 2u);  // policy 1: delivered with error (D06)
        } else {
            CHECK(h.buf[1] == BufState::HwOwned);
            CHECK_EQ(h.done_err, 0u);
            // A capture the DMA aborts after it started is not frame_dropped
            // (CSR14 RD!G122, migration D02).
            CHECK_EQ(h.dropped, 0u);
        }
        // Nothing of the aborted capture is written: its data was not issued yet (M16).
        CHECK(h.untouched(h.cfg.dma.base[1], 0x1000));
        // Shorter lines: written, rest of the line untouched, no error.
        Harness s;
        s.set_layout(48, 0);
        const auto px = packed_lines(s.frame(32, 3, true), true);
        CHECK(s.settle());
        CHECK(s.side_holds(0, px, 48));
        CHECK_EQ(s.ovf, 0u);
        CHECK(s.buf[0] == BufState::SwOwnedValid);
        (void)good;
    }
}

void dma_bounds() {
    // M05: a burst that would end beyond DMA_BUFFER_SIZE is not written, the
    // capture ends as a fault; last_valid_line = lines completed before it.
    Harness h;
    h.set_layout(40, 8);  // stride 48
    h.cfg.dma.size = 48 * 2 + 40;  // line 2 ends exactly at the end of the buffer, line 3 does not fit
    const auto px = packed_lines(h.frame(32, 6, true), true);
    CHECK(h.settle());
    CHECK_EQ(h.ovf, 1u);
    CHECK(h.buf[0] == BufState::SwOwnedError);
    CHECK_EQ(h.last_valid[0], 2u);
    for (unsigned n = 0; n < 3; ++n) CHECK(h.read(h.cfg.dma.base[0] + 48 * n, 40) == px[n]);
    CHECK(h.untouched(h.cfg.dma.base[0] + 48 * 3, 0x1000));
    CHECK_EQ(h.delivered, 1u);  // released with error (policy 1, reset value)
    // DMA_BUFFER_SIZE = 0 faults on the first line; address wrap above 4 GiB faults too.
    Harness z;
    z.set_layout(40, 0);
    z.cfg.dma.size = 0;
    z.frame(32, 2, true);
    CHECK(z.settle());
    CHECK(z.buf[0] == BufState::SwOwnedError && z.last_valid[0] == 0xFFFF && z.log.empty());
    Harness w;
    w.set_layout(40, 0);
    w.cfg.dma.base[0] = 0xFFFFFFC0u;  // 64 bytes below 4 GiB, size large
    w.cfg.dma.size = 0x10000;
    w.respond = [](const DmaCmd&) { return uint8_t(0); };  // a target that accepts the top of the space
    w.frame(32, 4, true);
    CHECK(w.settle());
    CHECK(w.buf[0] == BufState::SwOwnedError);
    CHECK_EQ(w.last_valid[0], 0u);  // line 0 (40 bytes) fits, line 1 would wrap
    for (const auto& b : w.log) CHECK(b.addr + b.data.size() <= 0x100000000ull);
}

// Bits 2:0 of the base, DMA_BUFFER_SIZE, META_AREA_SIZE and the stride are
// ignored at the claim (MAS14 B1342/B1381, migration D32): the capture is
// written at the masked addresses.
void dma_low_bits() {
    Harness h;
    h.set_layout(40, 12);           // stride 52 -> 48
    h.cfg.dma.base[0] += 5;          // -> base
    h.cfg.dma.size = 0x80000 + 3;    // -> 0x80000
    h.cfg.dma.meta_area_size = 0x80 + 7;
    const auto px = packed_lines(h.frame(32, 3, true), true);
    CHECK(h.settle());
    CHECK(h.buf[0] == BufState::SwOwnedValid);
    for (unsigned n = 0; n < 3; ++n) CHECK(h.read(kDdr + 48 * n, 40) == px[n]);
    CHECK(h.untouched(kDdr + 40, 8));
    // The record at B + 2R (masked R), never 0x28..0x7F.
    const uint64_t meta = kDdr + 2 * 0x80000;
    CHECK_EQ(h.read(meta, 1)[0], 0x01u);
    CHECK(h.untouched(meta + 0x24, 0x80 - 0x24));
}

void dma_claim_refused() {
    // dma_start = 0 or dma_abort = 1: no claim and nothing written; not a drop
    // (only "no free buffer" is a dma_drop, B1347, migration D03), so the
    // capture is delivered on the stream path.
    struct V {
        const char* what;
        std::function<void(Harness&)> set;
    };
    const V vs[] = {
        {"start", [](Harness& h) { h.cfg.dma.start = false; }},
        {"abort", [](Harness& h) { h.cfg.dma.abort = true; }},
    };
    for (const auto& v : vs) {
        Harness h;
        h.set_layout(40, 0);
        v.set(h);
        h.frame(32, 2, true);
        CHECK(h.settle());
        CHECK(h.log.empty());
        CHECK(h.untouched(kDdr, 0x200000));
        CHECK_EQ(h.dropped, 0u);
        CHECK_EQ(h.delivered, 1u);
        CHECK(h.buf[0] == BufState::HwOwned && h.frame_id[0] == 0);
        if (g_fail) std::fprintf(stderr, "  variant %s\n", v.what);
    }
    Harness off;
    off.cfg.dma.enable = false;
    off.cfg.fb.dma_enable = false;
    off.frame(32, 2, true);
    CHECK(off.settle());
    CHECK(off.log.empty());
    CHECK_EQ(off.delivered, 1u);  // D06, dma_enable = 0
}

void dma_cfg_latched() {
    // M09: base, pitch and size latched at the claim; a change during a capture
    // takes effect at the next claim.
    Harness h;
    h.set_layout(40, 0);
    h.frame(32, 6, true);
    for (unsigned i = 0; i < 150; ++i) h.step();
    CHECK(h.busy && h.buf[0] == BufState::HwOwned);  // the capture is being written
    h.cfg.dma.base[1] = uint32_t(kDdr + 0x200000);
    h.set_layout(40, 24);
    h.cfg.dma.size = 64;
    CHECK(h.settle());
    CHECK(h.buf[0] == BufState::SwOwnedValid);
    CHECK_EQ(h.ovf, 0u);
    const auto px = packed_lines(h.frame(32, 2, true, 2, 9), true);
    CHECK(h.settle());
    CHECK(h.read(kDdr + 0x200000, 40) == px[0]);
    CHECK(h.read(kDdr + 0x200000 + 64, 40) != px[1]);  // line 1 beyond size 64: fault
    CHECK(h.buf[1] == BufState::SwOwnedError);
}

void dma_overflow() {
    // A slow memory: the RAW data FIFO fills. Sensor path: beats lost -> the
    // capture is aborted (IRQ 13), the D-PHY side never stalls (M20).
    Harness h;
    h.mem_latency = 2000;
    h.cfg.dma.max_burst_len = 63;  // 8 bursts of 64 beats fill the 512-beat data FIFO before the command FIFO
    h.set_layout(800, 0);
    h.frame(640, 8, true);
    CHECK(h.settle());
    CHECK_EQ(h.ovf, 1u);
    CHECK(h.buf[0] == BufState::SwOwnedError);
    CHECK_EQ(h.dp.dma().max_raw_fifo_beats(), 512u);
    CHECK_EQ(h.delivered, 1u);
    // Single-beat bursts (max_burst_len reset value 0) against a target slower
    // than the beat rate: the command FIFO (16) fills first, same fault.
    Harness c;
    c.mem_latency = 10;
    c.cfg.dma.max_burst_len = 0;
    c.set_layout(800, 0);
    c.frame(640, 2, true);
    CHECK(c.settle());
    CHECK_EQ(c.ovf, 1u);
    CHECK(c.buf[0] == BufState::SwOwnedError);
    // TPG path: the generator is held instead, the frame lands whole.
    Harness t;
    t.mem_latency = 400;
    t.cfg.dma.max_burst_len = 15;  // command FIFO is the limit here
    t.cfg.tpg.enable = true;
    t.cfg.tpg.width = 640;
    t.cfg.tpg.height = 8;
    t.cfg.tpg.raw10 = true;
    t.set_layout(800, 0);
    for (unsigned i = 0; i < 400000 && t.done_ok == 0; ++i) t.step();
    t.cfg.tpg.enable = false;
    CHECK(t.settle());
    CHECK_EQ(t.ovf, 0u);
    CHECK(t.done_ok >= 1u);
    CHECK(t.buf[0] == BufState::SwOwnedValid);
}

void dma_back_to_back() {
    // FS of frame N+1 decoded while the tail of frame N is still in Line Buffer:
    // every beat goes to the buffer of its own capture (M18).
    Harness h;
    h.word_ps = 4000;  // one word per sys_clk cycle
    h.mem_latency = 0;
    h.set_layout(800, 0);
    std::vector<std::vector<Bytes>> f;
    for (unsigned i = 0; i < 2; ++i) {
        h.burst(bfm::short_packet(0, bfm::DT_FS, uint16_t(i + 1)), 0);
        std::vector<Pixels> px;
        for (unsigned y = 0; y < 4; ++y) {
            px.push_back(px_line(640, true, 50 * i + y));
            h.burst(bfm::long_packet(0, bfm::DT_RAW10, pack(px.back(), true)), 0);
        }
        h.burst(bfm::short_packet(0, bfm::DT_FE, uint16_t(i + 1)), 0);
        f.push_back(packed_lines(px, true));
    }
    CHECK(h.settle());
    CHECK(h.side_holds(0, f[0], 800));
    CHECK(h.side_holds(1, f[1], 800));
    CHECK_EQ(h.delivered, 2u);
    CHECK_EQ(h.done_ok, 2u);
}

void dma_ctl_drop() {
    // Control FSM drops a capture (CRC error) with a buffer claimed: counted
    // dropped once (M19); the buffer per err_frame_policy, no frame_received.
    for (bool release : {true, false}) {
        Harness h;
        h.cfg.dma.err_policy_release = release;
        h.set_layout(40, 0);
        h.frame(32, 6, true, 1, 0, [](unsigned y, Bytes& p) {
            if (y == 2) p[4 + 3] ^= 0x01;
        });
        CHECK(h.settle());
        CHECK_EQ(h.crc, 1u);
        CHECK_EQ(h.dropped, 1u);
        CHECK_EQ(h.delivered, 0u);
        if (release) {
            CHECK(h.buf[0] == BufState::SwOwnedError);
            CHECK_EQ(h.done_err, 1u);
        } else {
            CHECK(h.buf[0] == BufState::HwOwned);
            CHECK_EQ(h.done_err, 0u);
        }
        CHECK_EQ(h.done_ok, 0u);
        // The next frame lands whole on the next free side.
        if (release) h.release(0);
        const auto px = packed_lines(h.frame(32, 4, true, 2, 7), true);
        CHECK(h.settle());
        const unsigned side = h.active;
        CHECK(h.side_holds(side, px, 40));
        CHECK_EQ(h.delivered, 1u);
        CHECK_EQ(h.dropped + h.delivered, 2u);  // D06: ended = FRAME_COUNT + FRAME_DROP_COUNT
    }
}

// Review M4a F1: the ISP stalls with the stream and DMA paths both on; two
// frames reach their Frame End while the first one's data is still queued in
// Line Buffer. No buffer completes before its data; both land whole.
// Variant "three": a third frame behind the stalled ISP finds both buffers
// busy (dma_drop). Its Frame Start reloads the single pending binding of the
// channel before the first beat of frame 2 has reached the DMA, so frame 2 is
// bound to discard (MAS14 B1348 assumes the first beat of a frame arrives
// before the next Frame Start; frames smaller than Line Buffer behind a
// stalled ISP break that assumption, owner query OQ12, migration D58). Its
// buffer holds the record only and stays in ST_WRITE (no timeout, B1414)
// until software sets dma_abort.
void dma_stream_backlog() {
    for (bool refused : {false, true}) {  // refused: variant "three"
        Harness h;
        AxisMonitor axis;
        bool stall = true;
        axis.set_ready([&](uint64_t) { return !stall; });
        h.dp.set_axis_sink(&axis);
        h.cfg.fb.axis_enable = true;
        h.cfg.fb.stream_raw16 = false;
        h.set_layout(160, 0);  // 128 px RAW10
        std::vector<std::vector<Bytes>> f;
        const unsigned frames = refused ? 3 : 2;
        for (unsigned i = 0; i < frames; ++i) f.push_back(packed_lines(h.frame(128, 4, true, uint16_t(i + 1), 20 * i), true));
        for (unsigned i = 0; i < 20000 && !h.pending.empty(); ++i) h.step();
        h.run_idle(2000);
        // Every Frame End decoded, data still queued: no buffer complete, nothing
        // written for frame 2. frame_received comes at capture_end (CSR14
        // RD!G123, migration D02), independent of the data still in the pipe.
        CHECK(h.pending.empty());
        CHECK_EQ(h.done_ok, 0u);
        CHECK(h.buf[0] == BufState::HwOwned && h.buf[1] == BufState::HwOwned);
        CHECK_EQ(h.delivered, frames);
        CHECK(h.dp.line_buffer().fill() > 0);
        stall = false;
        if (!refused) {
            CHECK(h.settle());
            CHECK(h.side_holds(0, f[0], 160));
            CHECK(h.side_holds(1, f[1], 160));
            CHECK(h.buf[0] == BufState::SwOwnedValid && h.buf[1] == BufState::SwOwnedValid);
            CHECK_EQ(h.done_ok, 2u);
            CHECK_EQ(h.delivered, 2u);
            CHECK_EQ(h.dropped, 0u);
        } else {
            h.run_idle(20000);
            CHECK(h.side_holds(0, f[0], 160));
            CHECK(h.buf[0] == BufState::SwOwnedValid);
            CHECK_EQ(h.done_ok, 1u);
            CHECK_EQ(h.delivered, 3u);  // stream path: all three
            CHECK_EQ(h.dropped, 1u);    // frame 3: no free buffer
            // Buffer 1: its record written, no line of frame 2, still ST_WRITE.
            CHECK(h.dp.dma().buffer_fsm(1) == DmaEngine::Fsm::Write);
            CHECK(h.untouched(h.cfg.dma.base[1], 0x1000));
            CHECK_EQ(h.read(h.cfg.dma.base[1] + 2 * h.cfg.dma.size + 4, 1)[0], 2u);  // record word 1: frame_id 2
            // Recovery: dma_abort aborts the buffer in ST_WRITE (policy 1: SW_OWNED_ERROR).
            h.cfg.dma.abort = true;
            CHECK(h.settle());
            CHECK(h.buf[1] == BufState::SwOwnedError);
            CHECK_EQ(h.done_err, 1u);
        }
        CHECK(axis.violations().empty());
        // Stream output: all frames whole.
        CHECK_EQ(axis.lines().size(), 4u * frames);
    }
}


// ---------------------------------------------------------------- migration V3

Bytes words_le(const std::array<uint32_t, 9>& w) {
    Bytes b;
    for (uint32_t v : w)
        for (unsigned k = 0; k < 4; ++k) b.push_back(static_cast<uint8_t>(v >> (8 * k)));
    return b;
}

// Metadata Writer (MAS14 B1376-B1378, Tables 6-47/48/49, ABI V0.4): the record
// of the frame at B + 2R, byte for byte against an oracle built here; the
// embedded payload at +0x80 with its partial last word; software 3A and
// reserved 0x24..0x7F, the ch1 regions and the padding never written.
void dma_meta_record() {
    Harness h;
    h.cfg.pa.metadata_capture_en = true;
    h.cfg.fc.metadata_capture_en = true;
    h.cfg.fc.record_id = 0x5EED0001u;
    h.cfg.fc.expected_width = 32;
    h.cfg.fc.expected_height = 4;
    h.cfg.dma.meta_area_size = 0xC0;  // 0x80 + 6 payload bytes, rounded up to 64 (ABI V0.4)
    h.set_layout(40, 8);
    const Bytes emb = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5};
    h.burst(bfm::short_packet(0, bfm::DT_FS, 1));
    h.burst(bfm::long_packet(0, bfm::DT_EMBEDDED, emb));
    std::vector<Bytes> lines;
    for (unsigned y = 0; y < 4; ++y) {
        lines.push_back(pack(px_line(32, true, y), true));
        h.burst(bfm::long_packet(0, bfm::DT_RAW10, lines.back()));
    }
    h.burst(bfm::short_packet(0, bfm::DT_FE, 1));
    CHECK(h.settle());
    CHECK(h.buf[0] == BufState::SwOwnedValid);
    CHECK(h.side_holds(0, lines, 48));
    const uint64_t B = h.cfg.dma.base[0], R = h.cfg.dma.size, M = h.cfg.dma.meta_area_size;
    const std::array<uint32_t, 9> rec = {0x01u,  // version 1, VC 0, err_summary 0
                                         1u,     // frame_id
                                         uint32_t(h.last_ts), uint32_t(h.last_ts >> 32),
                                         0x5EED0001u,
                                         40u | (4u << 16),                      // byte_count of a line, line_count
                                         2u | (1u << 16) | (uint32_t(bfm::DT_RAW10) << 24),  // emb words / lines, DT
                                         0u, 0u};                               // extraction disabled
    CHECK(h.read(B + 2 * R, 36) == words_le(rec));
    CHECK(h.untouched(B + 2 * R + 0x24, 0x80 - 0x24));           // slot 2 reserved, 3A, reserved
    CHECK(h.read(B + 2 * R + 0x80, 6) == emb);
    CHECK(h.untouched(B + 2 * R + 0x86, M - 0x86));               // strobes of the partial word
    CHECK(h.untouched(B + R, R));                                  // RAW ch1 reserved
    CHECK(h.untouched(B + 2 * R + M, M));                          // metadata ch1 reserved
    // AXI IDs: RAW buffer 0 = 0, metadata buffer 0 = 2 (B0227/R59).
    unsigned meta = 0;
    for (const auto& c : h.log) {
        CHECK_EQ(c.awid(), c.meta ? 2u : 0u);
        meta += c.meta;
    }
    CHECK_EQ(meta, 2u);  // the payload burst and the record
}

// Payload passing the end of its metadata area is not written; the buffer is
// aborted and dma_buffer_overflow raised (B1377); the record arrives after the
// abort and is discarded (B1410).
void dma_meta_area_overflow() {
    Harness h;
    h.cfg.pa.metadata_capture_en = true;
    h.cfg.fc.metadata_capture_en = true;
    h.cfg.dma.meta_area_size = 0x88;  // room for 8 payload bytes
    h.set_layout(40, 8);
    const Bytes emb(12, 0x77);
    h.burst(bfm::short_packet(0, bfm::DT_FS, 1));
    h.burst(bfm::long_packet(0, bfm::DT_EMBEDDED, emb));
    h.burst(bfm::long_packet(0, bfm::DT_RAW10, pack(px_line(32, true, 0), true)));
    h.burst(bfm::short_packet(0, bfm::DT_FE, 1));
    CHECK(h.settle());
    CHECK(h.buf[0] == BufState::SwOwnedError);
    CHECK(h.ovf >= 1u);
    const uint64_t meta = h.cfg.dma.base[0] + 2 * h.cfg.dma.size;
    CHECK(h.untouched(meta + 0x88, 0x100));  // nothing beyond the area
    CHECK(h.untouched(meta, 0x24));          // the record was discarded
}

// AXI Engine (B1387): metadata IDs {1, b}; MAX_OUTSTANDING writes in flight at
// most; responses of different IDs may return out of order; a buffer is
// released only after its last response, the record included (B1382).
void dma_ids_outstanding() {
    Harness h;
    h.lanes = 16;  // the target would accept more than MAX_OUTSTANDING
    h.extra_latency = [](const DmaCmd& c) { return c.meta ? 30000u : 6000u; };  // records answer last
    h.cfg.pa.metadata_capture_en = true;
    h.cfg.fc.metadata_capture_en = true;
    h.set_layout(160, 0);  // 128 px RAW10: one 20-beat burst per line
    std::vector<std::vector<Bytes>> f;
    for (unsigned i = 0; i < 2; ++i) f.push_back(packed_lines(h.frame(128, 12, true, uint16_t(i + 1), 7 * i), true));
    CHECK(h.settle());
    CHECK(h.buf[0] == BufState::SwOwnedValid && h.buf[1] == BufState::SwOwnedValid);
    CHECK(h.side_holds(0, f[0], 160) && h.side_holds(1, f[1], 160));
    CHECK_EQ(h.dp.dma().max_inflight(), 8u);  // MAX_OUTSTANDING
    CHECK(h.max_flight <= 8u);
    // The record of buffer 1 carries ID 3.
    bool id3 = false;
    for (const auto& c : h.log) id3 |= c.meta && c.buf == 1 && c.awid() == 3;
    CHECK(id3);
    // RAW responses of buffer 0 came back before its record's (reordered across IDs),
    // and done_ok of buffer 0 only after that record response.
    size_t meta0 = h.resp_order.size(), raw0_last = 0;
    for (size_t i = 0; i < h.resp_order.size(); ++i) {
        if (h.resp_order[i].first == 2 && meta0 == h.resp_order.size()) meta0 = i;
        if (h.resp_order[i].first == 0) raw0_last = i;
    }
    CHECK(meta0 < h.resp_order.size() && raw0_last < meta0);
    CHECK_EQ(h.done_with_write_in_flight, 0u);
}

// ---- DmaEngine alone (cycle by cycle, no SysDatapath) -------------------------
struct Unit : DmaEvents {
    DmaEngine e;
    DmaConfig cfg;
    BufState buf[2] = {BufState::HwOwned, BufState::HwOwned};
    unsigned ok = 0, err = 0, ovf = 0;
    std::vector<DmaCmd> issued;
    Unit() : e(DmaParams{}) {
        e.set_events(this);
        cfg.enable = cfg.start = true;
        cfg.base = {0x80000000u, 0x80100000u};
        cfg.size = 0x1000;
        cfg.meta_area_size = 0x80;
        cfg.bytes_per_line = 16;
        cfg.line_padding = 0;
        e.reset(true);
    }
    void dma_set_buffer(unsigned s, BufState st, uint16_t) override { buf[s & 1] = st; }
    void dma_set_last_valid_line(unsigned, uint16_t) override {}
    void dma_set_active_buffer(unsigned) override {}
    void dma_busy(bool) override {}
    void dma_buf_done(bool o, uint32_t) override { (o ? ok : err)++; }
    void dma_overflow(uint32_t) override { ++ovf; }
    void dma_axi_error(uint8_t, uint8_t, uint32_t, uint32_t) override {}
    // One cycle: Frame Context outputs `now`, beats and metadata words, and an
    // AXI target answering every write OKAY at once (unless hold).
    bool hold = false;
    std::vector<DmaCmd> held;
    void step(const DmaFcIn& now = {}, const std::vector<OutBeat>& beats = {}, const std::vector<MetaWord>& meta = {},
              std::array<bool, 2> rel = {}) {
        e.begin_cycle(cfg, false, 0, now);
        for (const auto& b : beats)
            if (e.fbd_ready(true, b)) e.beat(b);
        for (const auto& w : meta) e.meta_word(w);
        e.end_cycle(now, rel);
        DmaCmd c;
        while (e.take_cmd(c)) {
            if (c.skip) continue;
            issued.push_back(c);
            if (hold) held.push_back(c);
            else e.complete(c, 0);
        }
    }
    void flush() {
        for (const auto& c : held) e.complete(c, 0);
        held.clear();
    }
    static DmaFcIn start(uint16_t fid) {  // lead Frame Start on VC0 opening slot 0
        DmaFcIn f;
        f.capture_start[0] = true;
        f.ev_fs = true;
        f.slot_frame_id = {fid, 0};
        return f;
    }
    static DmaFcIn end(bool dropped = false) {
        DmaFcIn f;
        f.capture_end[0] = true;
        f.capture_dropped[0] = dropped;
        return f;
    }
    static std::vector<OutBeat> line(bool sof) {  // 16 bytes = 2 beats
        OutBeat a, b;
        a.keep = b.keep = 0xFF;
        a.sof = sof;
        a.sol = true;
        b.eol = true;
        return {a, b};
    }
    static std::vector<MetaWord> record(uint16_t fid, uint16_t lines) {
        std::vector<MetaWord> v(9);
        v[0].data = 0x01;
        v[1].data = fid;
        v[5].data = 16u | (uint32_t(lines) << 16);
        v[8].last = true;
        return v;
    }
    void lines(unsigned n) {
        for (unsigned y = 0; y < n; ++y) {
            const auto l = line(y == 0);
            step({}, {l[0]});
            step({}, {l[1]});
        }
    }
};

// V8 review F3 (D72 revised): the Metadata Writer never holds more than
// CMD_FIFO_DEPTH commands or META_DATA_FIFO_DEPTH data beats, for every burst
// limit, when a record is split (Q5: at the burst limit and at a 4 KB
// boundary). The AXI target holds its responses (MAX_OUTSTANDING reached, the
// queues fill) and releases one every few cycles; a word is offered only when
// meta_ready and is offered again otherwise (never dropped). Every payload
// word and the whole record must reach DDR, the record in the split the Q5
// rule gives (oracle below, written from the rule, not from the model).
void dma_meta_cmd_fifo() {
    const DmaParams P{};
    // 1: one burst per word; 64: 32-beat bursts; 52: 26-beat bursts, so queued
    // bursts (52 beats) plus the open one (26) can pass the 64-beat data FIFO
    // unless the open burst is counted.
    for (const unsigned line_words : {1u, 64u, 52u})
    for (const unsigned limit : {1u, 2u, 4u, 32u})
        for (const bool cross : {false, true}) {
            Unit u;
            u.cfg.max_burst_len = static_cast<uint8_t>(limit - 1);
            u.cfg.size = 0x1000;
            u.cfg.meta_area_size = 0x2000;  // payload area (from +0x80) holds the 4 KB of the long-line case
            // Record of VC0 at base + 2R; `cross`: 16 bytes before a 4 KB boundary.
            const uint64_t rec = cross ? 0x80010FF0u : 0x80012000u;
            u.cfg.base = {static_cast<uint32_t>(rec - 2 * 0x1000), 0x80100000u};
            u.hold = true;
            u.step(Unit::start(1));
            u.step();
            std::vector<MetaWord> words;
            const unsigned n_payload = line_words == 1 ? 40 : line_words * 20;  // 20 embedded lines
            for (unsigned i = 0; i < n_payload; ++i) {
                MetaWord w;
                w.kind = true;
                w.sof = i == 0;
                w.last = (i + 1) % line_words == 0;  // end of an embedded line
                w.data = 0xE0000000u | i;
                words.push_back(w);
            }
            for (unsigned i = 0; i < 9; ++i) {
                MetaWord w;
                w.data = i == 1 ? 1u : 0xA0000000u | i;  // word 1: FRAME_ID 1
                w.last = i == 8;
                words.push_back(w);
            }
            size_t next = 0;
            unsigned not_ready = 0, max_cmds = 0, max_beats = 0;
            for (unsigned cyc = 0; cyc < 200000 && (next < words.size() || !u.held.empty()); ++cyc) {
                std::vector<MetaWord> in;
                if (next < words.size()) {
                    if (u.e.meta_ready()) in.push_back(words[next++]);
                    else ++not_ready;
                }
                u.step({}, {}, in);
                max_cmds = std::max(max_cmds, u.e.meta_cmds_queued());
                max_beats = std::max(max_beats, u.e.meta_fifo_used());
                const unsigned every = line_words == 1 ? 5 : 200;  // slow enough to fill the data FIFO with long bursts
                if (cyc % every == every - 1 && !u.held.empty()) {  // one response every `every` cycles
                    u.e.complete(u.held.front(), 0);
                    u.held.erase(u.held.begin());
                }
            }
            u.hold = false;
            u.flush();
            for (int i = 0; i < 10; ++i) u.step();
            std::printf("line %u words, limit %u cross %d: not ready %u cycles, commands max %u (model high-water %u), "
                        "data beats max %u (model %u)\n",
                        line_words, limit, cross ? 1 : 0, not_ready, max_cmds, u.e.max_meta_cmds(), max_beats,
                        u.e.max_meta_fifo_beats());
            CHECK_EQ(next, words.size());
            CHECK(not_ready > 0);  // the back-pressure was exercised
            CHECK(u.e.max_meta_cmds() <= P.cmd_fifo);
            CHECK(u.e.max_meta_fifo_beats() <= P.meta_fifo_beats);
            CHECK(max_cmds <= P.cmd_fifo && max_beats <= P.meta_fifo_beats);
            // DDR content: every payload byte once, the record whole.
            std::map<uint64_t, uint8_t> mem;
            unsigned rec_cmds = 0;
            for (const auto& c : u.issued) {
                if (!c.meta) continue;
                if (c.addr >= rec && c.addr < rec + 40) ++rec_cmds;
                for (size_t k = 0; k < c.data.size(); ++k)
                    if (c.strb[k]) {
                        CHECK(mem.count(c.addr + k) == 0);
                        mem[c.addr + k] = c.data[k];
                    }
            }
            for (unsigned i = 0; i < 9; ++i) {
                uint32_t v = 0;
                for (unsigned k = 0; k < 4; ++k) v |= uint32_t(mem.count(rec + 4 * i + k) ? mem[rec + 4 * i + k] : 0) << (8 * k);
                CHECK_EQ(v, words[n_payload + i].data);
            }
            unsigned payload_bytes = 0;
            for (const auto& [a, d] : mem) payload_bytes += a >= rec + 0x80;
            CHECK_EQ(payload_bytes, n_payload * 4);
            // Q5 oracle: 5 beats from `rec`, cut at `limit` beats and at 4 KB.
            unsigned expect = 0;
            for (uint64_t a = rec, left = 5; left;) {
                const uint64_t to4k = (0x1000 - (a & 0xFFF)) / 8;
                const uint64_t n = std::min<uint64_t>({left, to4k, std::min<uint64_t>(limit, P.meta_max_burst_beats)});
                ++expect;
                a += n * 8;
                left -= n;
            }
            CHECK_EQ(rec_cmds, expect);
            CHECK_EQ(u.e.meta_records_written(), 1u);
            CHECK_EQ(u.ovf, 0u);
        }
}

// Line count against the record (B1382, B1383 line_err, B1405): more lines
// than the record says aborts at once; fewer is seen once the next Frame Start
// of the channel has reached the DMA (moved).
void dma_line_count() {
    {  // long
        Unit u;
        u.step(Unit::start(1));
        u.step();
        u.lines(3);
        u.step(Unit::end(), {}, Unit::record(1, 2));
        for (int i = 0; i < 4; ++i) u.step();
        CHECK(u.buf[0] == BufState::SwOwnedError && u.err == 1 && u.ok == 0);
    }
    {  // short: 2 lines, record says 3; complete only... the next FS reveals it
        Unit u;
        u.step(Unit::start(1));
        u.step();
        u.lines(2);
        u.step(Unit::end(), {}, Unit::record(1, 3));
        for (int i = 0; i < 4; ++i) u.step();
        CHECK(u.e.buffer_fsm(0) == DmaEngine::Fsm::Write);  // waits: a line may still come
        u.step(Unit::start(2));  // next capture, buffer 1
        u.step();
        u.step({}, {Unit::line(true)[0]});  // its first beat: channel 0 moved on from buffer 0
        for (int i = 0; i < 4; ++i) u.step();
        CHECK(u.buf[0] == BufState::SwOwnedError && u.err == 1);
    }
    {  // exact: valid
        Unit u;
        u.step(Unit::start(1));
        u.step();
        u.lines(3);
        u.step(Unit::end(), {}, Unit::record(1, 3));
        for (int i = 0; i < 4; ++i) u.step();
        CHECK(u.buf[0] == BufState::SwOwnedValid && u.ok == 1);
    }
}

// A buffer aborted and claimed again between two beats of a channel never
// receives a beat of the earlier capture (B1359): the bindings to it are
// discarded when it leaves ST_WRITE.
void dma_stale_binding() {
    Unit u;
    u.step(Unit::start(1));
    u.step();
    u.lines(1);
    u.e.abort_req();  // Control FSM drop: buffer 0 aborted
    u.step(Unit::end(true));
    for (int i = 0; i < 4; ++i) u.step();
    CHECK(u.buf[0] == BufState::SwOwnedError);  // policy 1 (reset value)
    u.step({}, {}, {}, {true, false});  // release (policy 1: SW_OWNED_ERROR)
    const size_t n0 = u.issued.size();
    u.step(Unit::start(2));  // new capture: buffer 1 (other than the last claimed)
    u.step();
    // Late beats of the old frame on channel 0 (no Frame Start): discarded.
    const auto l = Unit::line(false);
    u.step({}, {l[0]});
    u.step({}, {l[1]});
    CHECK_EQ(u.issued.size(), n0);
    // Claim buffer 0 again later: still nothing of capture 1 lands in it.
    CHECK(u.e.buffer_fsm(1) == DmaEngine::Fsm::Write);
}

// A buffer in ST_DRAIN (every line and its record in the FIFOs) is not aborted
// by dma_abort_req or dma_abort; only a write error or soft_reset (B1397).
void dma_drain_kept() {
    Unit u;
    u.hold = true;
    u.step(Unit::start(1));
    u.step();
    u.lines(2);
    u.step(Unit::end(), {}, Unit::record(1, 2));
    u.step();
    CHECK(u.e.buffer_fsm(0) == DmaEngine::Fsm::Drain);
    u.e.abort_req();
    u.cfg.abort = true;
    for (int i = 0; i < 4; ++i) u.step();
    CHECK(u.e.buffer_fsm(0) == DmaEngine::Fsm::Drain);
    u.flush();
    u.cfg.abort = false;
    for (int i = 0; i < 4; ++i) u.step();
    CHECK(u.buf[0] == BufState::SwOwnedValid && u.ok == 1);
    // soft_reset in ST_DRAIN: aborted, back to ST_FREE without event.
    Unit v;
    v.hold = true;
    v.step(Unit::start(1));
    v.step();
    v.lines(2);
    v.step(Unit::end(), {}, Unit::record(1, 2));
    v.step();
    CHECK(v.e.buffer_fsm(0) == DmaEngine::Fsm::Drain);
    v.e.reset(false);
    v.step();
    CHECK(v.e.buffer_fsm(0) == DmaEngine::Fsm::Abort);
    v.flush();
    for (int i = 0; i < 4; ++i) v.step();
    CHECK(v.e.buffer_fsm(0) == DmaEngine::Fsm::Free && v.ok == 0 && v.err == 0);
}
}  // namespace

int main(int argc, char** argv) {
    const std::string which = argc > 1 ? argv[1] : "";
    const std::map<std::string, std::function<void()>> cases = {
        {"frame_raw10", [] { dma_frame(true, false); }},
        {"frame_raw12", [] { dma_frame(false, false); }},
        {"frame_raw10_to16", [] { dma_frame(true, true); }},
        {"frame_raw12_to16", [] { dma_frame(false, true); }},
        {"bursts", dma_bursts},
        {"pingpong", dma_pingpong},
        {"layout", dma_layout},
        {"bounds", dma_bounds},
        {"claim_refused", dma_claim_refused},
        {"low_bits", dma_low_bits},
        {"meta_record", dma_meta_record},
        {"meta_area_overflow", dma_meta_area_overflow},
        {"ids_outstanding", dma_ids_outstanding},
        {"line_count", dma_line_count},
        {"stale_binding", dma_stale_binding},
        {"drain_kept", dma_drain_kept},
        {"meta_cmd_fifo", dma_meta_cmd_fifo},
        {"cfg_latched", dma_cfg_latched},
        {"overflow", dma_overflow},
        {"back_to_back", dma_back_to_back},
        {"ctl_drop", dma_ctl_drop},
        {"stream_backlog", dma_stream_backlog},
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
