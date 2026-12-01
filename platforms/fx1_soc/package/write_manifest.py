#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Write BUILD_MANIFEST.json of the VP_FX1_V3.0 delivery (package_sdk.sh).

Records what the package was built from and what it contains, from the
sources themselves: the CDC-VP revision now and the one compiled into the
binary (`fx1_soc --version`), the tree state, compilers, the VP++ pin and
patch series, the FreeRTOS pin, the memory and IRQ map parsed from
fx1_memory_map.h, the samples with their golden hashes, the NPU (model drop,
ABI, features, knobs, fixtures with their provenance and the package-time
run of each, from package_sdk.sh), and the SHA-256 of
every binary artefact (including the firmware outputs the SDK repository does
not track). Python stdlib only.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import subprocess

VERSION = "VP_FX1_V3.0"


def sh(cmd, cwd=None):
    r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        raise SystemExit("write_manifest: %s failed:\n%s" % (" ".join(cmd), r.stdout))
    return r.stdout


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def memory_map(header):
    text = open(header).read()
    val = lambda name: int(re.search(r"#define\s+%s\s+FX1_U32\((0x[0-9A-Fa-f]+|\d+)\)" % name, text).group(1), 0)
    # Every FX1_<name>_BASE of the address-map section, so that a block added to
    # the header cannot be left out by hand. Size: FX1_<name>_APERTURE_SIZE, else
    # FX1_<name>_SIZE, else one APB slot. "reserved" in the comment: decoded,
    # nothing behind it (an access faults).
    section = text[text.index("Address map"):text.index("---- Harts")]
    regions, reserved = [], []
    for m in re.finditer(r"#define\s+FX1_(\w+)_BASE\s+FX1_U32\(\w+\)(.*)", section):
        name = m.group(1)
        size = next((k for k in ("FX1_%s_APERTURE_SIZE" % name, "FX1_%s_SIZE" % name)
                     if re.search(r"#define\s+%s\s" % k, text)), "FX1_APB_SLOT_SIZE")
        r = {"name": name, "base": "0x%08x" % val("FX1_%s_BASE" % name), "size": "0x%08x" % val(size)}
        (reserved if "reserved" in m.group(2) else regions).append(r)
    regions.sort(key=lambda r: int(r["base"], 16))
    irqs = {m.group(1): int(m.group(2)) for m in re.finditer(r"#define FX1_IRQ_(\w+)\s+FX1_U32\((\d+)\)", text)}
    return {
        "status": "VP placeholder values, pending the HAS; firmware must use fx1_memory_map.h, not literals",
        "regions": regions,
        "reserved_regions": reserved,
        "plic_sources": irqs,
        "harts": val("FX1_NUM_HARTS"),
        "mtime_hz": val("FX1_MTIME_HZ"),
        "firmware_image": {"base": "0x%08x" % val("FX1_FW_IMAGE_BASE"), "size": "0x%08x" % val("FX1_FW_IMAGE_SIZE")},
    }


def csi2_ip(source):
    """CSI-2 RX IP of this build: version, its specifications, and the build
    parameters of the fx1_soc instance (D62: the FX1 value, read from the
    platform header, kept apart from the component default)."""
    mm = os.path.join(source, "components", "FX1_Components", "fx1_map", "include", "fx1", "fx1_memory_map.h")
    regs = os.path.join(source, "components", "FX1_Components", "mipi-csi2", "driver", "include", "fx1_csi2",
                        "fx1_csi2_regs.h")
    def define(path, name):
        m = re.search(r"#define\s+" + name + r"\s+(?:FX1_U32\()?(0x[0-9A-Fa-f]+|\d+)u?", open(path).read())
        if not m:
            raise SystemExit("write_manifest: %s not found in %s" % (name, path))
        return int(m.group(1), 0)
    ver = define(regs, "FX1_CSI2_IP_VERSION_EXPECTED")
    ctl = os.path.join(source, "components", "FX1_Components", "mipi-csi2", "controller", "include", "fx1_csi2",
                       "csi2_rx_controller.h")
    m = re.search(r"unsigned max_outstanding = (\d+);", open(ctl).read())
    if not m:
        raise SystemExit("write_manifest: the component default MAX_OUTSTANDING not found in " + ctl)
    default_mo = int(m.group(1))
    return {
        "version": "%d.%d.%d" % (ver >> 16, (ver >> 8) & 0xFF, ver & 0xFF),
        "register_map": "FTEL_IP_MIPI_CSI2_RX_CONTROLLER_CSR_V1_4.xlsx (56 registers, 211 fields)",
        "mas": "FTEL_IP_MIPI_CSI-2_CONTROLLER_MAS_v1.4.docx",
        "max_outstanding": {"fx1_soc": define(mm, "FX1_CSI2_MAX_OUTSTANDING"), "component_default": default_mo,
                            "scope": "CSI DMA RAW and metadata writes; not the ISP ODMA"},
        "sensor_exposures": 1,
        "sensor_clock_lane": "non-continuous by default (VP deviation P16); --camera-clock continuous = MAS",
        "unsupported": [],
        "integration_deviations": [
            "PHY_STATUS.cl_ulps: read from the PHY receiver core's internal net (clock-lane UlpsActiveNot), "
            "which the delivered macro top does not export; valid after the PHY start-up (D74, OQ10 open for silicon)"],
        "bring_up_step13": "fx1_csi2_wait_stream_ready (MAS14 B1592), called by the camera manager after sensor stream-on",
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", required=True, help="package root (vp/, sw/)")
    ap.add_argument("--source", required=True, help="CDC-VP source tree")
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--tooldir", required=True)
    ap.add_argument("--samples", required=True, help="JSON list written by package_sdk.sh")
    ap.add_argument("--npu", required=True, help="NPU gate JSON written by package_sdk.sh")
    ap.add_argument("--manifest", required=True)
    a = ap.parse_args()

    rel = lambda p: os.path.relpath(p, a.out)
    binp = os.path.join(a.out, "vp", "bin", VERSION, "fx1_soc")
    ver = sh([binp, "--version"])
    npu_built = "SAURIA v4.7" in ver
    npu_sha = re.search(r"NPU model +manifest sha256 ([0-9a-f]{64}), VP ABI (\d+\.\d+)", ver)
    gate = json.load(open(a.npu))
    m = re.search(r"CDC-VP revision (\S+) \((\w+) at configure\)", ver)
    bt = re.search(r"build type +([^,]+), (.*)", ver)
    revision = sh(["git", "-C", a.source, "rev-parse", "HEAD"]).strip()
    status = sh(["git", "-C", a.source, "status", "--porcelain"]).strip()
    kernel = os.path.join(a.source, "third_party", "FreeRTOS-Kernel")
    cache = open(os.path.join(a.build_dir, "CMakeCache.txt")).read()
    cache_val = lambda k: (re.search(r"^%s:\w+=(.*)$" % k, cache, re.M) or [None, ""])[1]
    patches_dir = os.path.join(a.source, "cpu_models", "riscv_vp_plusplus", "patches")
    vpp_rev = re.search(r'set\(RISCV_VP_PLUSPLUS_REVISION "([0-9a-f]+)"',
                        open(os.path.join(a.source, "cpu_models", "riscv_vp_plusplus", "CMakeLists.txt")).read())

    artefacts = {}
    for d in ("vp/bin/%s" % VERSION, "sw/bootloader/build/%s" % VERSION):
        for name in sorted(os.listdir(os.path.join(a.out, d))):
            p = os.path.join(a.out, d, name)
            if os.path.isfile(p):
                artefacts[rel(p)] = {"sha256": sha256(p), "bytes": os.path.getsize(p),
                                     "tracked_by_sdk_repo": not d.startswith("sw/bootloader/build")}

    manifest = {
        "schema": "cdc-vp/fx1-sdk-manifest/1",
        "package": VERSION,
        "platform": "fx1_soc",
        "generated_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "summary": "FX1 SoC VP: 2 x RV32IMAFC (VP++) harts, FX1 bus, CLINT, PLIC, PL011-style UART, SYS_DMA, "
                   "FX1 ISP, DDR3 controller (ECC, preinitialized by the VP before the harts start), I2C0, "
                   "Ethernet MAC + PHY (no host network), CSI-2 RX camera path with --camera"
                   + (", SAURIA v4.7 NPU model (MMIO, IRQ, DMA; --no-npu removes it)" if npu_built else "") + ". "
                   "FreeRTOS V11.2.0 CLI on hart 0, boot IP check on hart 1. "
                   "Not a superset of VP_FX1_V2.0: different CPU, ABI and memory map; see README.md.",
        "source": {
            "repository": "CDC-VP",
            "package_revision": revision,
            "dirty_at_package_time": bool(status),
            "binary_revision": m.group(1) if m else "unknown",
            "binary_tree_state_at_configure": m.group(2) if m else "unknown",
            "revision_matches_binary": bool(m) and m.group(1) == revision,
        },
        "build": {
            "vp_build_type": bt.group(1) if bt else "unknown",
            "host_cxx": bt.group(2).strip() if bt else "unknown",
            "cmake_build_type": cache_val("CMAKE_BUILD_TYPE"),
            "systemc_home": cache_val("SYSTEMC_HOME"),
            "cross_gcc": sh([os.path.join(a.tooldir, "riscv-none-elf-gcc"), "--version"]).splitlines()[0],
            "firmware_abi": "-march=rv32imafc_zicsr_zifencei -mabi=ilp32f -mcmodel=medany",
        },
        "upstream": {
            "riscv_vp_plusplus": {
                "base_revision": vpp_rev.group(1) if vpp_rev else "unknown",
                "patches": {f: sha256(os.path.join(patches_dir, f)) for f in sorted(os.listdir(patches_dir))},
            },
            "freertos_kernel": {"version": "V11.2.0",
                                "commit": sh(["git", "-C", kernel, "rev-parse", "HEAD"]).strip()},
            "systemc": "2.3.4 (Accellera), shipped as %s" % next(
                (n for n in os.listdir(os.path.join(a.out, "vp", "bin", VERSION)) if n.startswith("libsystemc")), "?"),
        },
        "memory_map": memory_map(os.path.join(a.source, "components", "FX1_Components", "fx1_map", "include", "fx1",
                                              "fx1_memory_map.h")),
        "modeled": ["2 harts RV32IMAFC M-mode (VP++)", "FX1 bus with exclusive monitor", "CLINT", "PLIC",
                    "UART (PL011-style) + host TCP bridge", "SYS_DMA", "FX1 ISP",
                    "DDR3 controller (NATIVE_R2, DDR3-1600, 2 ranks 4 Gb x8, ECC; CSR, init, training, scrub, "
                    "power, error injection from the host)", "DDR_SYSCTRL sideband glue (VP only)", "boot SRAM",
                    "sim-control finisher (VP only)", "I2C0 host (functional)",
                    "Ethernet MAC (FTEL, MAS v1.0.7; functional LT) with descriptor DMA through the write guard, "
                    "RMII PHY on MDIO, scripted line peer (loopback, partner, none)",
                    "camera with --camera: CSI-2 RX controller + DMA (MIPI_DMA), detailed D-PHY RX model, "
                    "CCS-subset camera sensor model on I2C0"]
                   + (["NPU: SAURIA v4.7 model drop (native top + HasNpuTop) at the VP aperture, DMA through the "
                       "write guard (master 0x104); reference driver, job format, FreeRTOS `npu` commands, "
                       "job launcher and fixtures"] if npu_built else []),
        "absent": ([] if npu_built else ["NPU"]) + ["H.264/H.265", "host network (TAP)", "SPI/QSPI", "timers/WDT/PWM", "GPIO", "RTC",
                   "ADC", "TRNG", "OTP", "PMU/CMU/clock-reset", "caches", "MMU"],
        "camera": {
            "built": "CSI-2 RX" in ver,
            "option": "--camera [--camera-raw FILE] [--camera-clock continuous|noncontinuous]",
            "csi2_ip": csi2_ip(a.source),
            "dphy_model": "mipirxphy, converted to SystemC from RTL/netlists/analog models",
            "dphy_model_provenance": "pending: supplier, owner and original licence not confirmed",
            "firmware": "camera manager (CSI-2 -> ISP -> NV12), FreeRTOS CLI `camera` commands, "
                        "camera and camera -> ISP examples",
            "open_items": ["RAW12 zero-copy writes the ISP's IDMA_BUF_ADDR outside the ISP driver: "
                           "to be confirmed by the ISP owner",
                           "CSI-2 RX IP 1.2.0: VP readings of the CSR14/MAS14 ambiguities pending owner approval "
                           "(decision record CSI2_V14_DECISIONS, owner queries OQ1-OQ14)",
                           "drivers/camera/fx1_i2c.c completion check after preemption: reviewed and regression-"
                           "tested, sign-off by the CSI-2 owner pending"],
        },
        "ethernet": {
            "built": "--eth-peer" in sh([binp, "--help"]),
            "option": "--eth-peer loopback|partner|none (default loopback) [--eth-wb-delay-us N]",
            "firmware": "portable driver (drivers/eth/eth_drv) and FX1 manager (drivers/eth/fx1_eth), FreeRTOS CLI "
                        "`eth` commands, bare-metal example eth/eth_wiring.c (make eth)",
            "guide": "vp/doc/%s/eth/README.md" % VERSION,
            "limits": ["no host network: no TAP, no TCP/IP stack", "link fixed for a run by --eth-peer",
                       "functional, loosely timed: no throughput or latency figures"],
        },
        "npu": {
            "built": npu_built,
            "model": "SAURIA v4.7 model drop (components/npu_tlm/models/v4.7_model of CDC-VP, read in place)",
            "model_manifest_sha256": npu_sha.group(1) if npu_sha else "unknown",
            "vp_model_hash": gate["vp_model_hash"],
            "vp_id": gate["vp_id"],
            "vp_abi": gate["vp_abi"],
            "vp_abi_version": npu_sha.group(2) if npu_sha else "unknown",
            "features": gate["features"],
            "feature_names": gate["feature_names"],
            "banner": gate["banner"],
            "model_config": gate["model_config"],
            "knobs": "the drop's defaults: run_vp.sh npu modes and npu_run.py remove HAS_*, SAURIA_*, NPU_*, OBP_*, "
                     "GVU_*, FE_*, S1_* from the environment; a run counts only with the banner's env=none",
            "aperture": "0x13000000, 1 MiB (FX1_NPU_VP_BASE): VP integration address, not the silicon one",
            "irq": "PLIC source 4 (FX1_IRQ_NPU)",
            "options": "--no-npu removes it; --npu-host-watchdog-s N (exit 7); --npu-unguarded-dma (negative "
                       "control only)",
            "firmware": "drivers/npu (fx1_npu: probe, GEMM bank, rich lane A, DFC, ABORT/recovery, ownership lock; "
                        "fx1_npu_job: job format 1 and its executor), FreeRTOS CLI `npu info/status/selftest/run/"
                        "wait/reset`, npu_selftest (C oracle), npu_jobs/npu_job_gen.c (make npu-jobs)",
            "guide": "vp/doc/%s/npu/README.md" % VERSION,
            "fixtures_provenance": "generated by npu_job_gen (shipped as npu_jobs/npu_job_gen.c; make npu-jobs "
                                   "reproduces them byte for byte): synthetic data from fixed seeds, no network, "
                                   "weights or images; goldens from the firmware's C oracle, not from the model; the "
                                   "rich / DFC operations of chain, dfc, mixed, large, long and busy cross-checked "
                                   "with the drop's numpy reference (ref_program.py) in CDC-VP CI",
            "selftest": gate["selftest"],
            "fixtures": gate["fixtures"],
            "not_shipped": "the drop's data package (YOLOv8m / ViT programs, weights, COCO images), its sources and "
                           "tools: only the simulator links the model",
            "licence": "SAURIA design: Apache-2.0 WITH SHL-2.1 (licenses/SAURIA.SHL-2.1.txt, SAURIA.PROVENANCE.md); "
                       "the drop's notice: licenses/SAURIA-V4.7-DROP.THIRD_PARTY_NOTICES.md",
            "distribution_note": "SAURIA.PROVENANCE.md: publishing an NPU-enabled binary needs the separate approval "
                                 "of the rights owner of the SystemC implementation",
            "limits": ["operations: GEMM bank, GEMM_FUSED conv (one tile), MAX_POOL, AVG_POOL, ADD, neo MAX_POOL / "
                       "RESIDUAL; DMA_TENSOR, slice / concat, attention, layer norm are outside ABI 1.0",
                       "not a network runtime: structured jobs only; the drop's YOLOv8m program does not run",
                       "one job at a time, on hart 0 (the NPU task holds the ownership lock)",
                       "functional, loosely timed: model cycles and simulated times are not FX1 throughput"],
        },
        "isp_samples": json.load(open(a.samples)),
        "artefacts": artefacts,
    }
    with open(a.manifest, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")


if __name__ == "__main__":
    main()
