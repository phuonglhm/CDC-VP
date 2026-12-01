#include "fx1_csi2/error_capture.h"

namespace fx1::csi2 {

void ErrorCaptureUnit::reset(bool full) {
    if (full) fid_q_ = {};
    newest_fid_ = prev_fid_ = 0;
    arm_new_ = true;  // ARM_NEW (Table 6-65, soft_reset row)
    arm_prev_ = false;
    error_capture_ = 0;
}

bool ErrorCaptureUnit::clock(const In& in) {
    // Capture Tracker (B1166): a new capture is taken into account before the
    // triggers of the same cycle (B1177, B1195).
    std::array<bool, 2> chg{};
    for (unsigned n = 0; n < 2; ++n)
        chg[n] = in.cur_frame_id[n] != fid_q_[n] && in.cur_frame_id[n] != 0 && in.cur_frame_id[n] != newest_fid_;
    const bool new_cap = chg[0] || chg[1];
    const uint16_t new_id = chg[0] ? in.cur_frame_id[0] : in.cur_frame_id[1];
    fid_q_ = in.cur_frame_id;
    const uint16_t newest_n = new_cap ? new_id : newest_fid_;
    const uint16_t prev_n = new_cap ? newest_fid_ : prev_fid_;
    const bool arm_new_n = new_cap ? true : arm_new_;
    const bool arm_prev_n = new_cap ? arm_new_ : arm_prev_;

    // Trigger Select (B1172).
    const unsigned vc_k = in.err_vc & 1u;
    const uint16_t fid_k = in.cur_frame_id[vc_k];
    const uint16_t line_k = in.cur_line[vc_k];
    std::array<bool, kTriggers> hit_new{}, hit_prev{};
    bool rec_new = false, any_prev = false;
    for (unsigned i = 0; i < kTriggers; ++i) {
        const uint16_t fid_t = kKnown[i] ? fid_k : newest_n;
        hit_new[i] = in.trg[i] && arm_new_n && fid_t == newest_n && fid_t != 0;
        hit_prev[i] = in.trg[i] && kKnown[i] && arm_prev_n && fid_t == prev_n && fid_t != 0;
        rec_new = rec_new || hit_new[i];
        any_prev = any_prev || hit_prev[i];
    }
    const bool rec_prev = !rec_new && any_prev;
    unsigned sel = 0;
    for (unsigned i = kTriggers; i-- > 0;)
        if (rec_new ? hit_new[i] : hit_prev[i]) sel = i;  // lowest index wins

    // Record and arming (B1181).
    const bool rec = rec_new || rec_prev;
    if (rec) {
        const bool known = kKnown[sel];
        const uint32_t fault_vc = known ? vc_k : 3u;
        const uint16_t fault_fid = known ? fid_k : newest_n;
        const uint32_t fault_line = known ? line_k : 0xFFFFu;
        error_capture_ = (fault_vc << 30) | (uint32_t(fault_fid & 0x3FFF) << 16) | (fault_line & 0xFFFFu);
    }
    newest_fid_ = newest_n;
    prev_fid_ = prev_n;
    arm_new_ = rec_new ? false : arm_new_n;
    arm_prev_ = rec ? false : arm_prev_n;
    return rec;
}

}  // namespace fx1::csi2
