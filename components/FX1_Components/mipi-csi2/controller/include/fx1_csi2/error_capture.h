// Error Capture Unit of the Interrupt & Error Aggregator (MAS14 Block No. 11,
// B1157-B1195, Tables 6-61 to 6-65): ERROR_CAPTURE holds the first error of the
// newest capture that has an error, tracking the newest and the previous
// capture with one arm bit each. sys_clk cycle model, plain C++.
#pragma once

#include <array>
#include <cstdint>

namespace fx1::csi2 {

class ErrorCaptureUnit {
public:
    // Trigger index i of Table 6-61 (the IRQ_STATUS bit order).
    enum Trigger : unsigned { kFrameSync = 0, kCrc = 1, kEcc2 = 2, kWc = 3, kLaneAbort = 4, kTriggers = 5 };

    struct In {
        std::array<bool, kTriggers> trg{};
        unsigned err_vc = 0;                         // channel of the known-channel triggers (bit 0)
        std::array<uint16_t, 2> cur_frame_id{};      // cur_frame_id_vcn in the cycle
        std::array<uint16_t, 2> cur_line{};          // cur_line_vcn in the cycle
    };

    // resetn / full_reset (full) or soft_reset. fid_q is reset by resetn only (B1167).
    void reset(bool full);
    // One sys_clk edge. Returns true when error_capture was written this cycle.
    bool clock(const In& in);
    uint32_t error_capture() const { return error_capture_; }
    uint16_t newest_fid() const { return newest_fid_; }
    uint16_t prev_fid() const { return prev_fid_; }
    bool arm_new() const { return arm_new_; }
    bool arm_prev() const { return arm_prev_; }

private:
    static constexpr std::array<bool, kTriggers> kKnown{true, true, false, true, false};  // B1164
    std::array<uint16_t, 2> fid_q_{};
    uint16_t newest_fid_ = 0, prev_fid_ = 0;
    bool arm_new_ = true, arm_prev_ = false;
    uint32_t error_capture_ = 0;
};

}  // namespace fx1::csi2
