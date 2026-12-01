// fx1_soc: run one firmware image on the FX1 SoC VP.
//
//   fx1_soc --fw <image.elf> [--timeout-ms N] [--quantum-ns N] [--uart-log FILE]
//           [--quiet-uart] [--trace] [--no-exclusive-monitor] [--load ADDR:FILE ...]
//           [--dump ADDR:LEN:FILE ...] [--uart0-socket PORT [--uart0-wait]]
//           [--uart0-rx-file FILE [--uart0-rx-delay-us N]]
//           [--ddr-boot preinit|firmware] [--ddr3-ecc on|off]
//           [--ddr3-fault T_US:KIND[:ARG] ...] [--camera [--camera-raw FILE]
//           [--camera-fault FRAME:crc[:LINE]|FRAME:no-fe ...] [--camera-frame-id-preset N]
//           [--csi-dma-fault write-error:N]]
//           [--dump-isp-demosaic DIR] [--isp-stream-spool DIR [--isp-stream-max-mib N]
//           [--isp-stream-hold-us N] [--isp-stream-fault foreign-ack]]
//           [--isp-dma-fault idma-error:N|odma-error:N|idma-stall:N[:US]]
//           [--traffic-report FILE [--traffic-window MASTER:LO:HI ...]]
//           [--bw-report FILE [--bw-dump-nv12 DIR] | --bw-marker]
//           [--no-npu] [--npu-host-watchdog-s N]
//
// Time resolution is 1 fs (the detailed D-PHY model of the camera needs it;
// set for every run so that a run with and without --camera is timed alike).
//
// Simulated time: with --ddr-boot preinit (default) the DDR3 controller is
// initialized and scrubbed before the CPUs run; --timeout-ms, --uart0-rx-delay-us
// and --ddr3-fault times count from that CPU release.
//
// Exit status: 0 PASS, 1 FAIL (firmware reported a code), 2 timeout (no verdict
// within the simulated-time budget), 3 simulator or integration error, 4 usage
// (also a --dump-isp-demosaic DIR that cannot be used), 5 PASS but the
// VP-only ISP Demosaic capture failed (host I/O), 6 PASS but the VP-only ISP stream
// bridge failed (a published frame not captured, a protocol violation, host I/O),
// 7 the NPU host watchdog fired (the model did not let simulated time advance
// for --npu-host-watchdog-s seconds of wall time while it had work).
//
// --isp-stream-spool: Ctrl+C once forwards a stop request to the firmware (it drains
// and stops; the run ends with the firmware's verdict), twice is a hard stop.

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <systemc>
#include <tlm>

#include <fx1_isp/fx1_isp_debug.h>

#include "fx1_soc_build_info.h"
#include "fx1_soc_top.h"
#include "isp_stream_bridge.h"
#include "bw_recorder.h"

namespace {

void version()
{
    std::cout << "fx1_soc " << fx1_soc_build::package << " (FX1 SoC VP, 2 x RV32IMAFC VP++ harts)\n"
              << "  CDC-VP revision " << fx1_soc_build::git_revision << " (" << fx1_soc_build::git_state
              << " at configure)\n"
              << "  build type      " << fx1_soc_build::build_type << ", " << fx1_soc_build::cxx_compiler << "\n"
              << "  SystemC         " << sc_core::sc_release() << "\n"
              << "  RISC-V VP++     " << fx1_soc_build::vpp_revision << " + CDC-VP patch series\n"
              << "  firmware ABI    " << fx1_soc_build::firmware_abi << "\n"
              << "  camera          "
              << (cdc::platforms::fx1_soc::fx1_soc_top::camera_built()
                      ? "CSI-2 RX + D-PHY + CCS sensor model (--camera)"
                      : "not built (configure with -DFX1_BUILD_MIPI_CSI2=ON)")
              << "\n"
              << "  NPU             "
              << (cdc::platforms::fx1_soc::fx1_soc_top::npu_built()
                      ? "SAURIA v4.7 at 0x13000000 (present by default; --no-npu removes it)"
                      : "not built (configure with -DFX1_SOC_ENABLE_NPU=ON)")
              << "\n";
    if (cdc::platforms::fx1_soc::fx1_soc_top::npu_built()) {
        const std::uint32_t abi = cdc::platforms::fx1_soc::fx1_soc_top::npu_abi();
        std::cout << "  NPU model       manifest sha256 " << fx1_soc_build::npu_model_manifest_sha256 << ", VP ABI "
                  << (abi >> 16) << "." << (abi & 0xFFFFu) << "\n";
    }
}

void usage()
{
    std::cerr << "usage: fx1_soc --fw <image.elf> [--timeout-ms N] [--quantum-ns N] "
                 "[--uart-log FILE] [--quiet-uart] [--trace] [--no-exclusive-monitor]\n"
                 "              [--load ADDR:FILE ...] [--dump ADDR:LEN:FILE ...]\n"
                 "              [--uart0-socket PORT [--uart0-wait]] [--uart0-rx-file FILE [--uart0-rx-delay-us N]]\n"
                 "              [--uart0-rx-byte-us N]\n"
                 "              [--ddr-boot preinit|firmware] [--ddr3-ecc on|off] [--ddr3-fault T_US:KIND[:ARG] ...]\n"
                 "              [--camera [--camera-raw FILE] [--camera-fault FRAME:crc[:LINE]|FRAME:no-fe ...]\n"
                 "                        [--camera-frame-id-preset N] [--csi-dma-fault write-error:N]\n"
                 "                        [--camera-clock continuous|noncontinuous]]\n"
                 "              [--eth-peer loopback|partner|none]\n"
                 "              [--eth-unguarded-dma] [--npu-unguarded-dma] [--eth-wb-delay-us N] [--dump-isp-demosaic DIR]\n"
                 "              [--isp-stream-spool DIR [--isp-stream-max-mib N] [--isp-stream-hold-us N]\n"
                 "              [--isp-stream-fault foreign-ack]]\n"
                 "              [--isp-dma-fault idma-error:N|odma-error:N|idma-stall:N[:US]]\n"
                 "              [--traffic-report FILE [--traffic-window MASTER:LO:HI ...]]\n"
                 "              [--bw-report FILE [--bw-dump-nv12 DIR] | --bw-marker]\n"
                 "              [--no-npu] [--npu-host-watchdog-s N]\n"
                 "  --version           print the build identity (package, CDC-VP revision) and exit\n"
                 "  --uart0-socket      UART console over TCP on 127.0.0.1:PORT (connect with nc)\n"
                 "  --uart0-wait        with --uart0-socket: wait for the client before starting\n"
                 "  --uart0-rx-file     inject FILE into UART RX (deterministic console input)\n"
                 "  --uart0-rx-delay-us start the injection N us of simulated time after CPU release\n"
                 "  --uart0-rx-byte-us  RX pacing, one byte per N us (default 10, about 1 Mbaud;\n"
                 "                      87 = 115200 8N1)\n"
                 "  --no-exclusive-monitor  upstream VP++ LR/SC bus-lock model, no DMA\n"
                 "                          participation (negative control only)\n"
                 "  --timeout-ms  simulated-time budget in ms from CPU release (default 1000);\n"
                 "                0 = no limit (run until the firmware's verdict or Ctrl-C)\n"
                 "  --ddr-boot    preinit (default): the platform initializes the DDR3 controller\n"
                 "                (init, training, ECC scrub), preloads the DDR image and then\n"
                 "                releases the CPUs. firmware: the CPUs start at once from\n"
                 "                BootROM/SRAM and the firmware initializes the DDR3 itself\n"
                 "                (the ELF must not contain DDR segments; --load is refused)\n"
                 "  --ddr3-ecc    on (default) | off: the controller's ECC build option\n"
                 "  --realtime    never let simulated time run ahead of wall-clock time\n"
                 "                (interactive consoles: an idle system sleeps instead of\n"
                 "                racing through simulated time)\n"
                 "  --quantum-ns  TLM global quantum, a multiple of the 10 ns ISS cycle "
                 "(default 1000)\n"
                 "  --load        before the CPUs run, copy FILE into DDR at ADDR (host data\n"
                 "                such as a RAW frame; after the DDR3 preinit); may be repeated\n"
                 "  --dump        after the run, write LEN bytes of DDR at ADDR (hex or\n"
                 "                decimal) to FILE; may be repeated\n"
                 "  --camera      CSI-2 RX controller (CSR 0x1104_0000, PLIC source 7) with its\n"
                 "                D-PHY and a CCS camera sensor model on I2C0 (address 0x10);\n"
                 "                without it MIPI_CSR answers DECERR and source 7 stays low\n"
                 "  --camera-raw  frames for the sensor: 16-bit little-endian samples, W x H\n"
                 "                per frame at the mode firmware sets (default: built-in pattern)\n"
                 "  --camera-fault  VP-only fault injection on the sensor link (with --camera; not a\n"
                 "                SoC model), by the frame it hits (1-based, frames the sensor starts):\n"
                 "                FRAME:crc[:LINE]  the payload CRC of line LINE (default 0) is sent\n"
                 "                inverted; FRAME:no-fe  the frame's Frame End is not sent; may be repeated\n"
                 "  --camera-frame-id-preset  VP-only test hook (with --camera): the CSI-2 RX FRAME_ID\n"
                 "                counter (14 bits) is set to N (0..16383) after the power-on reset; the\n"
                 "                first capture gets N + 1 (0 is skipped at the wrap)\n"
                 "  --camera-clock  sensor clock lane (with --camera): noncontinuous (default) returns\n"
                 "                it to LP-11 between frames, a VP deviation from MAS14 (P16) kept for the\n"
                 "                host cost; continuous keeps the HS clock running (MAS14)\n"
                 "  --csi-dma-fault  VP-only fault injection (with --camera): write-error:N  the N-th\n"
                 "                CSI-2 RX RAW DMA write (counted from boot) gets a bus error (SLVERR)\n"
                 "  --eth-peer    line side of the Ethernet PHY (MAC CSR 0x1103_0000, PLIC source 6):\n"
                 "                loopback (default): frames come back to the MAC; partner: a station\n"
                 "                that echoes each frame to its sender; none: link down\n"
                 "  --eth-unguarded-dma  the Ethernet DMA bypasses its write guard (negative\n"
                 "                control only: its writes no longer cancel LR reservations)\n"
                 "  --npu-unguarded-dma  the NPU DMA bypasses its write guard (negative control\n"
                 "                only, as --eth-unguarded-dma)\n"
                 "  --eth-wb-delay-us  fault injection: every DES0 write-back of the Ethernet DMA\n"
                 "                is held N us (0..100000) after its completion is signalled, so\n"
                 "                firmware sees DONE with OWN still 1 (MAS 9.3; default 0: off)\n"
                 "  --dump-isp-demosaic  VP-only host debug, not an ISP output: every ISP frame's\n"
                 "                RGB at the Demosaic output, before CCM (RGB12 in LE16), into\n"
                 "                DIR/frames/<key>.rgb16/.png/.json, one line per frame in\n"
                 "                DIR/index.jsonl; only frames retired with every output DONE\n"
                 "                are published. DIR must be new or empty. No CSR, IRQ, DMA or\n"
                 "                timing change\n"
                 "  --isp-stream-spool  VP-only host bridge of the ISP RAW-sequence stream (FreeRTOS\n"
                 "                `isp stream`, docs/ISP_STREAM_CONTRACT.md): every frame the firmware\n"
                 "                publishes is copied (DDR debug read) into DIR/frames.nv12 + frames.jsonl\n"
                 "                and acknowledged; DIR/status.json at the end. DIR must be new or empty.\n"
                 "                Ctrl+C: stop request (drain), twice: hard stop\n"
                 "  --isp-stream-max-mib  with --isp-stream-spool: spool budget, handed to the firmware\n"
                 "                with the session: it submits only the frames that fit, then stops\n"
                 "                (LIMIT); a budget below one frame is refused at start (default: none)\n"
                 "  --isp-stream-hold-us  fault injection: the bridge holds every frame N us of\n"
                 "                simulated time (1..1000000) before it copies and acknowledges it,\n"
                 "                as a slow host (default 0: off)\n"
                 "  --isp-stream-fault  fault injection: foreign-ack: the first ACK is written into a\n"
                 "                record whose session the bridge altered (the firmware must refuse it)\n"
                 "  --traffic-report  VP-only: count the transactions of MIPI_DMA (with --camera),\n"
                 "                ISP_IDMA and ISP_ODMA (reads, writes and bytes when issued, address\n"
                 "                range, returned, errors, outstanding)\n"
                 "                and write them to FILE after the run (absent unless given)\n"
                 "  --traffic-window  with --traffic-report: MASTER:LO:HI (MIPI_DMA, ISP_IDMA or\n"
                 "                ISP_ODMA; inclusive byte range), may be repeated: a transaction of\n"
                 "                that master not wholly inside one window is counted outside=N\n"
                 "  --bw-report   VP-only bandwidth measurement (plan CSI_ISP_BW): a JSONL event log\n"
                 "                in FILE (window marks, CSI received payload, AXI4-Stream totals,\n"
                 "                MIPI_DMA / ISP_IDMA / ISP_ODMA transactions with issue and response\n"
                 "                times, ISP outputs); also enables the window marker at SIM_CTRL 0xC.\n"
                 "                Only listens: no payload, TREADY or timing changes\n"
                 "  --bw-marker   the window marker register alone, no recorder (control run of the\n"
                 "                same firmware without observers)\n"
                 "  --bw-dump-nv12  with --bw-report: each DONE NV12 output into DIR (new or empty),\n"
                 "                read by backdoor (no bus traffic), named in the report\n"
                 "  --isp-dma-fault  VP-only fault injection (absent unless given; not a SoC model)\n"
                 "                on one ISP DMA master, counted from boot:\n"
                 "                idma-error:N  the N-th IDMA read gets a bus error (DMA_ERR.AXI_RD)\n"
                 "                odma-error:N  the N-th ODMA write gets a bus error (DMA_ERR.AXI_WR)\n"
                 "                idma-stall:N[:US]  the N-th IDMA read is held US us (default 1000000),\n"
                 "                then completes: the frame misses the firmware's budget, no error\n"
                 "                (reported \"pending\" if the run ends first)\n"
                 "  --no-npu      no NPU in this run: its aperture (0x1300_0000) answers DECERR and\n"
                 "                PLIC source 4 stays low (default: present when the binary has it)\n"
                 "  --npu-host-watchdog-s  exit with status 7 when the NPU has work but simulated\n"
                 "                time does not advance for N s of wall time (default 600; 0 = off)\n"
              << cdc::platforms::fx1_soc::ddr3_fault_usage();
}

// Finite number of milliseconds, > 0, or exactly 0 for "no limit"; false on
// anything else.
bool parse_timeout(const std::string& text, double& value)
{
    try {
        std::size_t used = 0;
        value = std::stod(text, &used);
        return used == text.size() && std::isfinite(value) && value >= 0;
    } catch (const std::exception&) {
        return false;
    }
}

// Positive whole multiple of 10 ns (the VP++ ISS cycle).
bool parse_quantum(const std::string& text, unsigned long& value)
{
    try {
        std::size_t used = 0;
        value = std::stoul(text, &used);
        return used == text.size() && value >= 10 && value % 10 == 0;
    } catch (const std::exception&) {
        return false;
    }
}

struct dump_request {
    std::uint64_t address = 0, length = 0;
    std::string path;
};

bool parse_dump(const std::string& text, dump_request& request)
{
    const auto first = text.find(':');
    const auto second = first == std::string::npos ? first : text.find(':', first + 1);
    if (second == std::string::npos) return false;
    try {
        std::size_t used = 0;
        request.address = std::stoull(text.substr(0, first), &used, 0);
        if (used != first) return false;
        const auto len = text.substr(first + 1, second - first - 1);
        request.length = std::stoull(len, &used, 0);
        if (used != len.size() || !request.length) return false;
    } catch (const std::exception&) {
        return false;
    }
    request.path = text.substr(second + 1);
    return !request.path.empty();
}

// Decimal or hex unsigned value no larger than `max`.
bool parse_uint(const std::string& text, unsigned long max, unsigned long& value)
{
    try {
        std::size_t used = 0;
        value = std::stoul(text, &used, 0);
        return used == text.size() && value <= max;
    } catch (const std::exception&) {
        return false;
    }
}

// Ctrl+C with the ISP stream bridge: the first forwards a stop request (the bridge
// thread writes it at its next wake), a second one is a hard stop.
extern "C" void on_sigint(int)
{
    cdc::platforms::fx1_soc::IspStreamBridge::request_user_stop();
    if (cdc::platforms::fx1_soc::IspStreamBridge::user_stop_requests() >= 2) {
        std::signal(SIGINT, SIG_DFL);
        std::raise(SIGINT);
    }
}

// ADDR:FILE for --load.
bool parse_load(const std::string& text, dump_request& request)
{
    const auto colon = text.find(':');
    if (colon == std::string::npos || colon == 0) return false;
    try {
        std::size_t used = 0;
        request.address = std::stoull(text.substr(0, colon), &used, 0);
        if (used != colon) return false;
    } catch (const std::exception&) {
        return false;
    }
    request.path = text.substr(colon + 1);
    return !request.path.empty();
}

} // namespace

int sc_main(int argc, char* argv[])
{
    // Before any sc_time exists (P02: the D-PHY model needs femtoseconds).
    sc_core::sc_set_time_resolution(1, sc_core::SC_FS);
    using cdc::platforms::fx1_soc::fx1_soc_top;
    cdc::platforms::fx1_soc::fx1_soc_options options;
    double timeout_ms = 1000.0;
    unsigned long quantum_ns = 1000;
    std::vector<dump_request> dumps, loads;
    std::string demosaic_dir;

    bool camera_clock_given = false;  // --camera-clock needs --camera
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(4);
            }
            return argv[++i];
        };
        if (arg == "--version") {
            version();
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        }
        if (arg == "--fw") options.firmware = value();
        else if (arg == "--timeout-ms") {
            if (!parse_timeout(value(), timeout_ms)) {
                usage();
                return 4;
            }
        }
        else if (arg == "--quantum-ns") {
            if (!parse_quantum(value(), quantum_ns)) {
                usage();
                return 4;
            }
        }
        else if (arg == "--uart0-socket") {
            unsigned long port = 0;
            if (!parse_uint(value(), 65535, port)) {
                usage();
                return 4;
            }
            options.uart_socket = static_cast<int>(port);
        }
        else if (arg == "--uart0-wait") options.uart_wait = true;
        else if (arg == "--realtime") options.realtime = true;
        else if (arg == "--uart0-rx-file") options.uart_rx_file = value();
        else if (arg == "--uart0-rx-byte-us") {
            unsigned long us = 0;
            if (!parse_uint(value(), 1000000ul, us) || us == 0) {
                usage();
                return 4;
            }
            options.uart_rx_byte_us = static_cast<unsigned>(us);
        }
        else if (arg == "--uart0-rx-delay-us") {
            unsigned long us = 0;
            if (!parse_uint(value(), 1000000000ul, us)) {
                usage();
                return 4;
            }
            options.uart_rx_delay_us = static_cast<unsigned>(us);
        }
        else if (arg == "--load") {
            dump_request request;
            if (!parse_load(value(), request)) {
                usage();
                return 4;
            }
            loads.push_back(request);
        }
        else if (arg == "--traffic-report") {
            options.traffic_report = value();
        }
        else if (arg == "--bw-report") options.bw_report = value();
        else if (arg == "--bw-marker") options.bw_marker = true;
        else if (arg == "--bw-dump-nv12") options.bw_dump_nv12 = value();
        else if (arg == "--dump") {
            dump_request request;
            if (!parse_dump(value(), request)) {
                usage();
                return 4;
            }
            dumps.push_back(request);
        }
        else if (arg == "--ddr-boot") {
            const std::string mode = value();
            if (mode == "preinit") options.ddr_boot = cdc::platforms::fx1_soc::DdrBoot::preinit;
            else if (mode == "firmware") options.ddr_boot = cdc::platforms::fx1_soc::DdrBoot::firmware;
            else {
                usage();
                return 4;
            }
        }
        else if (arg == "--ddr3-ecc") {
            const std::string mode = value();
            if (mode == "on") options.ddr3_ecc = true;
            else if (mode == "off") options.ddr3_ecc = false;
            else {
                usage();
                return 4;
            }
        }
        else if (arg == "--ddr3-fault") {
            cdc::platforms::fx1_soc::Ddr3Fault fault;
            std::string why;
            if (!cdc::platforms::fx1_soc::parse_ddr3_fault(value(), fault, why)) {
                std::cerr << "fx1_soc: --ddr3-fault: " << why << '\n';
                usage();
                return 4;
            }
            options.ddr3_faults.push_back(fault);
        }
        else if (arg == "--uart-log") options.uart_log = value();
        else if (arg == "--quiet-uart") options.uart_stdout = false;
        else if (arg == "--trace") options.bus_trace = true;
        else if (arg == "--no-exclusive-monitor") options.exclusive_monitor = false;
        else if (arg == "--camera") options.camera = true;
        else if (arg == "--camera-raw") options.camera_raw = value();
        else if (arg == "--camera-fault") {
            const std::string spec = value();
            const std::size_t c1 = spec.find(':');
            const std::string kind = c1 == std::string::npos ? std::string() : spec.substr(c1 + 1, spec.find(':', c1 + 1) - c1 - 1);
            const std::size_t c2 = c1 == std::string::npos ? std::string::npos : spec.find(':', c1 + 1);
            unsigned long frame = 0, line = 0;
            cdc::platforms::fx1_soc::fx1_soc_options::camera_fault f;
            if (c1 == std::string::npos || !parse_uint(spec.substr(0, c1), 1000000ul, frame) || frame == 0 ||
                (kind != "crc" && kind != "no-fe") ||
                (c2 != std::string::npos && (kind != "crc" || !parse_uint(spec.substr(c2 + 1), 65535ul, line)))) {
                usage();
                return 4;
            }
            f.frame = static_cast<unsigned>(frame);
            f.no_fe = kind == "no-fe";
            f.line = static_cast<unsigned>(line);
            options.camera_faults.push_back(f);
        }
        else if (arg == "--camera-clock") {
            const std::string v = value();
            if (v == "continuous") options.camera_continuous_clock = true;
            else if (v == "noncontinuous") options.camera_continuous_clock = false;
            else {
                usage();
                return 4;
            }
            camera_clock_given = true;
        }
        else if (arg == "--camera-frame-id-preset") {
            unsigned long n = 0;
            if (!parse_uint(value(), 16383ul, n)) {
                usage();
                return 4;
            }
            options.camera_frame_id_preset = static_cast<int>(n);
        }
        else if (arg == "--traffic-window") {
            const std::string spec = value();
            const std::size_t c1 = spec.find(':');
            const std::size_t c2 = c1 == std::string::npos ? c1 : spec.find(':', c1 + 1);
            unsigned long lo = 0, hi = 0;
            cdc::platforms::fx1_soc::fx1_soc_options::traffic_window w;
            if (c2 == std::string::npos) {
                usage();
                return 4;
            }
            w.master = spec.substr(0, c1);
            if ((w.master != "MIPI_DMA" && w.master != "ISP_IDMA" && w.master != "ISP_ODMA") ||
                !parse_uint(spec.substr(c1 + 1, c2 - c1 - 1), 0xFFFFFFFFul, lo) ||
                !parse_uint(spec.substr(c2 + 1), 0xFFFFFFFFul, hi) || hi < lo) {
                usage();
                return 4;
            }
            w.lo = lo;
            w.hi = hi;
            options.traffic_windows.push_back(w);
        }
        else if (arg == "--csi-dma-fault") {
            const std::string spec = value();
            unsigned long nth = 0;
            if (spec.rfind("write-error:", 0) != 0 || !parse_uint(spec.substr(12), 4000000000ul, nth) || nth == 0) {
                usage();
                return 4;
            }
            options.csi_dma_fault_nth = nth;
        }
        else if (arg == "--dump-isp-demosaic") demosaic_dir = value();
        else if (arg == "--isp-stream-spool") options.isp_stream_spool = value();
        else if (arg == "--isp-stream-max-mib") {
            unsigned long mib = 0;
            if (!parse_uint(value(), 1ul << 20, mib) || mib == 0) {
                usage();
                return 4;
            }
            options.isp_stream_max_bytes = static_cast<std::uint64_t>(mib) << 20;
        }
        else if (arg == "--isp-stream-fault") {
            if (value() != "foreign-ack") {
                usage();
                return 4;
            }
            options.isp_stream_foreign_ack = true;
        }
        else if (arg == "--isp-dma-fault") {
            const std::string spec = value();
            const std::size_t colon = spec.find(':');
            const std::string kind = spec.substr(0, colon);
            const std::string rest = colon == std::string::npos ? std::string() : spec.substr(colon + 1);
            const std::size_t colon2 = rest.find(':');
            unsigned long nth = 0, hold = 1000000;
            const unsigned k = kind == "idma-error" ? 1u : kind == "odma-error" ? 2u : kind == "idma-stall" ? 3u : 0u;
            if (!k || colon == std::string::npos || !parse_uint(rest.substr(0, colon2), 4000000000ul, nth) || nth == 0 ||
                (colon2 != std::string::npos &&
                 (k != 3u || !parse_uint(rest.substr(colon2 + 1), 100000000ul, hold) || hold == 0))) {
                usage();
                return 4;
            }
            options.isp_dma_fault_kind = k;
            options.isp_dma_fault_nth = nth;
            options.isp_dma_fault_hold_us = hold;
        }
        else if (arg == "--isp-stream-hold-us") {
            unsigned long us = 0;
            if (!parse_uint(value(), 1000000ul, us) || us == 0) {
                usage();
                return 4;
            }
            options.isp_stream_hold_us = static_cast<unsigned>(us);
        }
        else if (arg == "--eth-peer") {
            const std::string mode = value();
            if (mode != "loopback" && mode != "partner" && mode != "none") {
                usage();
                return 4;
            }
            options.eth_peer = mode;
        }
        else if (arg == "--eth-unguarded-dma") options.eth_unguarded_dma = true;
        else if (arg == "--npu-unguarded-dma") options.npu_unguarded_dma = true;
        else if (arg == "--eth-wb-delay-us") {
            unsigned long us = 0;
            if (!parse_uint(value(), 100000ul, us)) {
                usage();
                return 4;
            }
            options.eth_wb_delay_us = static_cast<unsigned>(us);
        }
        else if (arg == "--no-npu") options.npu = false;
        else if (arg == "--npu-host-watchdog-s") {
            unsigned long s = 0;
            if (!parse_uint(value(), 86400ul, s)) {
                usage();
                return 4;
            }
            options.npu_host_watchdog_s = static_cast<unsigned>(s);
        }
        else {
            usage();
            return 4;
        }
    }
    if (options.firmware.empty() ||
        ((!options.camera_raw.empty() || !options.camera_faults.empty() || options.camera_frame_id_preset >= 0 ||
          options.csi_dma_fault_nth || camera_clock_given) &&
         !options.camera) ||
        (!options.traffic_windows.empty() && options.traffic_report.empty()) ||
        std::any_of(options.traffic_windows.begin(), options.traffic_windows.end(),
                    [&](const auto& w) { return w.master == "MIPI_DMA" && !options.camera; }) ||
        ((options.isp_stream_max_bytes || options.isp_stream_hold_us || options.isp_stream_foreign_ack) &&
         options.isp_stream_spool.empty()) ||
        (!options.bw_dump_nv12.empty() && options.bw_report.empty()) ||
        (options.bw_marker && !options.bw_report.empty())) {
        usage();
        return 4;
    }
    if (options.camera && !fx1_soc_top::camera_built()) {
        std::cerr << "fx1_soc: --camera: this build has no camera (configure with -DFX1_BUILD_MIPI_CSI2=ON)\n";
        return 4;
    }

    // VP-only ISP Demosaic capture: the directory is checked before the run.
    std::unique_ptr<cdc::components::fx1_isp::demosaic_dump> demosaic;
    if (!demosaic_dir.empty()) {
        try {
            demosaic = std::make_unique<cdc::components::fx1_isp::demosaic_dump>(demosaic_dir);
        } catch (const std::exception& error) {
            std::cerr << "fx1_soc: --dump-isp-demosaic: " << error.what() << '\n';
            return 4;
        }
        options.isp_demosaic = demosaic.get();
    }

    // VP-only bandwidth NV12 dump: a new or empty directory, checked before the run.
    if (!options.bw_dump_nv12.empty()) {
        std::error_code ec;
        const std::filesystem::path dir(options.bw_dump_nv12);
        if (std::filesystem::exists(dir, ec) &&
            (!std::filesystem::is_directory(dir, ec) || !std::filesystem::is_empty(dir, ec))) {
            std::cerr << "fx1_soc: --bw-dump-nv12: " << options.bw_dump_nv12
                      << " is not empty (nothing is removed: give a new or empty directory)\n";
            return 4;
        }
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            std::cerr << "fx1_soc: --bw-dump-nv12: cannot create " << options.bw_dump_nv12 << '\n';
            return 4;
        }
    }
    if (!options.bw_report.empty()) {
        using cdc::platforms::fx1_soc::BwRecorder;
        std::string cmd = "[";
        for (int i = 0; i < argc; ++i) cmd += (i ? "," : "") + BwRecorder::q(argv[i]);
        cmd += "]";
        options.bw_header = {
            {"package", BwRecorder::q(fx1_soc_build::package)},
            {"revision", BwRecorder::q(fx1_soc_build::git_revision)},
            {"revision_state", BwRecorder::q(fx1_soc_build::git_state)},
            {"build_type", BwRecorder::q(fx1_soc_build::build_type)},
            {"systemc", BwRecorder::q(sc_core::sc_release())},
            {"timeout_ms", std::to_string(timeout_ms)},
            {"command", cmd},
        };
    }

    // VP-only ISP stream spool: the directory is checked before the run.
    if (!options.isp_stream_spool.empty()) {
        std::error_code ec;
        const std::filesystem::path dir(options.isp_stream_spool);
        if (std::filesystem::exists(dir, ec) &&
            (!std::filesystem::is_directory(dir, ec) || !std::filesystem::is_empty(dir, ec))) {
            std::cerr << "fx1_soc: --isp-stream-spool: " << options.isp_stream_spool
                      << " is not empty (nothing is removed: give a new or empty directory)\n";
            return 4;
        }
        std::signal(SIGINT, on_sigint);
    }

    try {
        // Before the harts are built: the VP++ ISS reads the quantum in its constructor.
        tlm::tlm_global_quantum::instance().set(
            sc_core::sc_time(static_cast<double>(quantum_ns), sc_core::SC_NS));
        fx1_soc_top top("fx1_soc", options);
        std::cout << top.ddr3_banner() << '\n';
        if (!top.camera_banner().empty()) std::cout << "[fx1_soc] camera: " << top.camera_banner() << '\n';
        std::cout << "[fx1_soc] ethernet: " << top.eth_banner() << '\n';
        std::cout << "[fx1_soc] npu: " << top.npu_banner() << '\n';
        for (const auto& l : loads) top.load_ddr(l.address, l.path);
        const auto wall_start = std::chrono::steady_clock::now();
        top.run_until_cpu_release();
        if (options.ddr_boot == cdc::platforms::fx1_soc::DdrBoot::preinit)
            std::cout << "[fx1_soc] DDR3 preinit done (init, training, ECC scrub, preload): CPUs released at "
                      << top.cpu_release_time() << '\n';
        if (timeout_ms > 0)
            sc_core::sc_start(sc_core::sc_time(timeout_ms, sc_core::SC_MS));
        else
            sc_core::sc_start(); /* until the firmware's verdict (sim-control stops) */
        const double wall_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_start).count();

        for (const auto& d : dumps) top.dump_ddr(d.address, d.length, d.path);
        bool bw_ok = true;
        if (!options.bw_report.empty()) {
            const char* reason = top.outcome() == fx1_soc_top::result::pass   ? "pass"
                                 : top.outcome() == fx1_soc_top::result::fail ? "fail"
                                                                              : "timeout";
            bw_ok = top.bw_finish(reason);
            std::cout << "[fx1_soc] bw report: " << options.bw_report << (bw_ok ? "" : " (REPORT OR DUMP ERROR)")
                      << '\n';
        }
        if (!options.traffic_report.empty()) {
            std::ofstream tr(options.traffic_report);
            tr << top.traffic_report();
            std::cout << "[fx1_soc] traffic:\n" << top.traffic_report();
        }

        std::uint64_t instret = 0;
        std::cout << "\n[fx1_soc] simulated " << sc_core::sc_time_stamp();
        for (unsigned hart = 0; hart < top.harts(); ++hart) {
            std::cout << ", hart" << hart << " instret=" << top.instret(hart);
            instret += top.instret(hart);
        }
        std::cout << "\n[fx1_soc] quantum " << quantum_ns << " ns, host " << wall_s << " s, "
                  << (wall_s > 0 ? instret / wall_s / 1e6 : 0.0) << " MIPS (all harts)\n";
        std::cout << "[fx1_soc] atomics: " << top.atomics_report() << '\n';
        std::cout << "[fx1_soc] ddr3: " << top.ddr3_report() << '\n';
        std::cout << "[fx1_soc] ethernet: " << top.eth_report() << '\n';
        if (top.npu_present()) std::cout << "[fx1_soc] npu: " << top.npu_report() << '\n';
        bool stream_ok = true;
        if (top.isp_stream_enabled()) {
            top.isp_stream_finish();
            for (const auto& e : top.isp_stream_errors()) std::cout << "[fx1_soc] isp stream: " << e << '\n';
            stream_ok = top.isp_stream_ok();
            std::cout << "[fx1_soc] isp stream (VP host bridge): " << top.isp_stream_report() << '\n';
        }
        if (options.isp_dma_fault_kind)
            std::cout << "[fx1_soc] isp dma fault (injection): " << top.isp_dma_fault_report() << '\n';
        if (!top.camera_fault_report().empty())
            std::cout << "[fx1_soc] camera fault (injection): " << top.camera_fault_report() << '\n';
        bool demosaic_ok = true;
        if (demosaic) {
            demosaic->finish();  // frames without an end: incomplete
            unsigned completed = 0;
            for (const auto& c : demosaic->captures()) completed += c.status == "frame_completed";
            for (const auto& e : demosaic->errors()) std::cout << "[fx1_soc] isp demosaic: " << e << '\n';
            demosaic_ok = demosaic->ok();
            std::cout << "[fx1_soc] isp demosaic (VP debug tap, pre-CCM): " << demosaic->captures().size()
                      << " frame(s), " << completed << " completed, index " << demosaic_dir << "/index.jsonl"
                      << (demosaic_ok ? "" : ", CAPTURE ERROR") << '\n';
        }

        switch (top.outcome()) {
        case fx1_soc_top::result::pass:
            std::cout << "[fx1_soc] RESULT PASS\n";
            return !demosaic_ok ? 5 : !stream_ok ? 6 : bw_ok ? 0 : 7;
        case fx1_soc_top::result::fail:
            std::cout << "[fx1_soc] RESULT FAIL code=0x" << std::hex << top.fail_code() << std::dec
                      << '\n';
            return 1;
        default:
            std::cout << "[fx1_soc] RESULT TIMEOUT after " << timeout_ms << " ms simulated (from CPU release)";
            for (unsigned hart = 0; hart < top.harts(); ++hart)
                std::cout << ", hart" << hart << " pc=0x" << std::hex << top.pc(hart) << std::dec;
            std::cout << '\n';
            return 2;
        }
    } catch (const std::exception& error) {
        std::cerr << "[fx1_soc] ERROR " << error.what() << '\n';
        return 3;
    }
}
