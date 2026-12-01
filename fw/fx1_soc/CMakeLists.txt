# FX1 SoC firmware. Included from platforms/fx1_soc when a RISC-V bare-metal
# toolchain is found (FX1_RISCV_PREFIX). Every image is compiled with the cross
# compiler through custom commands, never with the host CC/CXX, and each test
# image is registered as a ctest case that runs on the fx1_soc simulator.

set(FX1_FW_MAP_INCLUDE "${CMAKE_SOURCE_DIR}/components/FX1_Components/fx1_map/include")
set(FX1_FW_COMMON "${CMAKE_CURRENT_SOURCE_DIR}/common")
# C register headers of FX1 IPs (dma/fx1_dma_regs.h, ...).
set(FX1_FW_IP_INCLUDES "${CMAKE_SOURCE_DIR}/components/FX1_Components/dma/include")
# C register ABI of the NPU (fx1_npu/fx1_npu_regs.h, plan FX1_NPU_V47 N2).
set(FX1_FW_NPU_INCLUDE "${CMAKE_SOURCE_DIR}/components/FX1_Components/npu/include")
set(FX1_FW_CC "${FX1_RISCV_PREFIX}gcc")
# Portable Ethernet driver (compiled per image with the cross compiler, never
# the host-built eth_drv library).
set(_eth_drv "${CMAKE_SOURCE_DIR}/components/FX1_Components/ethernet/driver")

# CVA6 configuration of the FX1 harts (plan D6). ilp32f: the toolchain's
# multilib for rv32imafc is rv32imafc_zicsr_zaamo_zalrsc/ilp32f.
set(FX1_FW_ARCH_FLAGS -march=rv32imafc_zicsr_zifencei -mabi=ilp32f -mcmodel=medany)
# --param=min-pagesize=0: BootROM and other MMIO live at low addresses; without
# it GCC treats a constant address below 4 KiB as null + offset (-Warray-bounds).
set(FX1_FW_CFLAGS ${FX1_FW_ARCH_FLAGS} -O2 -g -std=c11 -ffreestanding -fno-builtin
    --param=min-pagesize=0
    -ffunction-sections -fdata-sections -Wall -Wextra -Werror
    -I${FX1_FW_COMMON} -I${FX1_FW_MAP_INCLUDE} -I${FX1_FW_IP_INCLUDES} -I${FX1_FW_NPU_INCLUDE})

set(FX1_FW_LDS "${CMAKE_CURRENT_BINARY_DIR}/fx1.ld")
add_custom_command(
    OUTPUT ${FX1_FW_LDS}
    COMMAND ${FX1_FW_CC} -E -P -x c -DFX1_LINKER_SCRIPT -I${FX1_FW_MAP_INCLUDE}
            ${FX1_FW_COMMON}/fx1.ld.S -o ${FX1_FW_LDS}
    DEPENDS ${FX1_FW_COMMON}/fx1.ld.S ${FX1_FW_MAP_INCLUDE}/fx1/fx1_memory_map.h
    COMMENT "fx1 fw: linker script"
    VERBATIM)

set(FX1_FW_COMMON_SOURCES ${FX1_FW_COMMON}/crt0.S ${FX1_FW_COMMON}/fx1_fw.c)
set(FX1_FW_COMMON_DEPENDS ${FX1_FW_COMMON_SOURCES} ${FX1_FW_COMMON}/fx1_fw.h
    ${FX1_FW_MAP_INCLUDE}/fx1/fx1_memory_map.h ${FX1_FW_IP_INCLUDES}/dma/fx1_dma_regs.h
    ${FX1_FW_NPU_INCLUDE}/fx1_npu/fx1_npu_regs.h ${FX1_FW_LDS})

# fx1_firmware(<name> SOURCES <files...> [DEFINES d...] [INCLUDES dir...] [DEPENDS f...]
#              [CFLAGS flag...])
#   -> ${CMAKE_CURRENT_BINARY_DIR}/<name>.elf
function(fx1_firmware name)
    cmake_parse_arguments(FW "" "" "SOURCES;DEFINES;INCLUDES;DEPENDS;CFLAGS" ${ARGN})
    set(elf "${CMAKE_CURRENT_BINARY_DIR}/${name}.elf")
    set(extra "")
    foreach(d ${FW_DEFINES})
        list(APPEND extra -D${d})
    endforeach()
    foreach(i ${FW_INCLUDES})
        list(APPEND extra -I${i})
    endforeach()
    list(APPEND extra ${FW_CFLAGS})
    add_custom_command(
        OUTPUT ${elf}
        COMMAND ${FX1_FW_CC} ${FX1_FW_CFLAGS} ${extra} -nostdlib -nostartfiles
                -T ${FX1_FW_LDS} -Wl,--gc-sections -Wl,--no-warn-rwx-segments
                ${FX1_FW_COMMON_SOURCES} ${FW_SOURCES} -lgcc -o ${elf}
        DEPENDS ${FX1_FW_COMMON_DEPENDS} ${FW_SOURCES} ${FW_DEPENDS}
        COMMENT "fx1 fw: ${name}.elf"
        VERBATIM)
    add_custom_target(fx1_fw_${name} ALL DEPENDS ${elf})
endfunction()

# ── DDR3 (DDR3 VP subtask 5) ────────────────────────────────────────────────
# ddr3/: reference bring-up and test helpers (not a driver); the C register
# headers come from the DDR3 IP (components/FX1_Components/ddr3/include) and
# fx1_map (fx1_ddr_sysctrl.h).
set(FX1_FW_DDR3 "${CMAKE_CURRENT_SOURCE_DIR}/ddr3")
set(FX1_FW_DDR3_REGS "${CMAKE_SOURCE_DIR}/components/FX1_Components/ddr3/include")
set(FX1_FW_DDR3_INCLUDES ${FX1_FW_DDR3} ${FX1_FW_DDR3_REGS})
set(FX1_FW_DDR3_SOURCES ${FX1_FW_DDR3}/ddr3_fw.c ${FX1_FW_DDR3}/ddr3_probe.S)
set(FX1_FW_DDR3_DEPENDS ${FX1_FW_DDR3}/ddr3_fw.h ${FX1_FW_DDR3}/ddr3_ref_1600.h
    ${FX1_FW_DDR3_REGS}/fx1_ddr3/fx1_ddr3_regs.h ${FX1_FW_DDR3_REGS}/fx1_ddr3/provisional_encodings.h
    ${FX1_FW_MAP_INCLUDE}/fx1/fx1_ddr_sysctrl.h)

# BootROM images (--ddr-boot firmware): crt0_rom.S + fx1_rom.ld put code and
# read-only data in BootROM and data/stacks in SRAM; nothing in DDR.
set(FX1_FW_ROM_LDS "${CMAKE_CURRENT_BINARY_DIR}/fx1_rom.ld")
add_custom_command(
    OUTPUT ${FX1_FW_ROM_LDS}
    COMMAND ${FX1_FW_CC} -E -P -x c -DFX1_LINKER_SCRIPT -I${FX1_FW_MAP_INCLUDE}
            ${FX1_FW_COMMON}/fx1_rom.ld.S -o ${FX1_FW_ROM_LDS}
    DEPENDS ${FX1_FW_COMMON}/fx1_rom.ld.S ${FX1_FW_MAP_INCLUDE}/fx1/fx1_memory_map.h
    COMMENT "fx1 fw: BootROM linker script"
    VERBATIM)

# fx1_rom_firmware(<name> SOURCES <files...> [DEFINES d...] [DEPENDS f...])
#   -> ${CMAKE_CURRENT_BINARY_DIR}/<name>.elf, a BootROM image with the DDR3 helpers.
#   An image that does not fit BootROM (2 MiB) or SRAM (1 MiB) fails to link.
function(fx1_rom_firmware name)
    cmake_parse_arguments(FW "" "" "SOURCES;DEFINES;DEPENDS" ${ARGN})
    set(elf "${CMAKE_CURRENT_BINARY_DIR}/${name}.elf")
    set(extra "")
    foreach(d ${FW_DEFINES})
        list(APPEND extra -D${d})
    endforeach()
    foreach(i ${FX1_FW_DDR3_INCLUDES})
        list(APPEND extra -I${i})
    endforeach()
    add_custom_command(
        OUTPUT ${elf}
        COMMAND ${FX1_FW_CC} ${FX1_FW_CFLAGS} ${extra} -nostdlib -nostartfiles
                -T ${FX1_FW_ROM_LDS} -Wl,--gc-sections -Wl,--no-warn-rwx-segments
                ${FX1_FW_COMMON}/crt0_rom.S ${FX1_FW_COMMON}/fx1_fw.c ${FX1_FW_DDR3_SOURCES}
                ${FW_SOURCES} -lgcc -o ${elf}
        DEPENDS ${FX1_FW_COMMON}/crt0_rom.S ${FX1_FW_COMMON}/fx1_fw.c ${FX1_FW_COMMON}/fx1_fw.h
                ${FX1_FW_ROM_LDS} ${FX1_FW_MAP_INCLUDE}/fx1/fx1_memory_map.h ${FX1_FW_DDR3_SOURCES}
                ${FX1_FW_DDR3_DEPENDS} ${FW_SOURCES} ${FW_DEPENDS}
        COMMENT "fx1 fw: ${name}.elf (BootROM)"
        VERBATIM)
    add_custom_target(fx1_fw_${name} ALL DEPENDS ${elf})
endfunction()

# fx1_boot_image(<name> APP <image> [DEFINES d...]): the BootROM loader
# (boot/boot_loader.c) with the stripped DDR image <image>.elf embedded in
# BootROM. The loader initializes the DDR3 controller and starts the image.
function(fx1_boot_image name)
    cmake_parse_arguments(B "" "APP" "DEFINES" ${ARGN})
    set(app "${CMAKE_CURRENT_BINARY_DIR}/${B_APP}.elf")
    set(stripped "${CMAKE_CURRENT_BINARY_DIR}/${name}.app.elf")
    add_custom_command(
        OUTPUT ${stripped}
        COMMAND ${FX1_RISCV_PREFIX}objcopy --strip-all ${app} ${stripped}
        DEPENDS ${app}
        COMMENT "fx1 fw: ${B_APP}.elf stripped for ${name}"
        VERBATIM)
    set(blob "${CMAKE_CURRENT_BINARY_DIR}/${name}_app_image.S")
    file(WRITE ${blob}
        "/* Generated: ${B_APP}.elf embedded in BootROM for boot_loader.c. */\n"
        "    .section .app_image, \"a\"\n    .balign 8\n"
        "    .global fx1_app_image, fx1_app_image_end\n"
        "fx1_app_image:\n    .incbin \"${stripped}\"\nfx1_app_image_end:\n")
    fx1_rom_firmware(${name} SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/boot/boot_loader.c ${blob}
                     DEFINES ${B_DEFINES} DEPENDS ${stripped})
endfunction()

# fx1_smoke_test(<name> [TIMEOUT_MS ms]): build tests/<name>/main.c and run it
# twice, with the default 1 us TLM quantum and with 10 us (plan C11: results
# must not depend on how the hart's time is batched).
function(fx1_smoke_test name)
    cmake_parse_arguments(T "" "TIMEOUT_MS;SOURCE" "EXTRA_SOURCES;DEFINES;INCLUDES;DEPENDS" ${ARGN})
    if(NOT T_TIMEOUT_MS)
        set(T_TIMEOUT_MS 200)
    endif()
    if(NOT T_SOURCE)
        set(T_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/tests/${name}/main.c)
    endif()
    fx1_firmware(${name} SOURCES ${T_SOURCE} ${T_EXTRA_SOURCES}
                 DEFINES ${T_DEFINES} INCLUDES ${T_INCLUDES} DEPENDS ${T_DEPENDS})
    foreach(variant "" "_q10us")
        if(variant STREQUAL "_q10us")
            set(quantum 10000)
        else()
            set(quantum 1000)
        endif()
        add_test(NAME fx1_smoke_${name}${variant}
                 COMMAND $<TARGET_FILE:fx1_soc> --fw ${CMAKE_CURRENT_BINARY_DIR}/${name}.elf
                         --timeout-ms ${T_TIMEOUT_MS} --quantum-ns ${quantum}
                         --uart-log ${CMAKE_CURRENT_BINARY_DIR}/${name}${variant}.uart.log)
        # Pass requires exit status 0 (sim-control PASS); the regex additionally
        # catches a verdict line that disagrees with the status.
        set_tests_properties(fx1_smoke_${name}${variant} PROPERTIES
            TIMEOUT 120
            LABELS "fx1;fx1_smoke"
            FAIL_REGULAR_EXPRESSION "\\[fx1_soc\\] (RESULT FAIL|RESULT TIMEOUT|ERROR)")
    endforeach()
endfunction()

# fx1_expect_test(<name> RC <status> REGEX <regex> [IMAGE <elf name>]
#                 [ARGS <simulator args...>] [LABEL <label>]): the image must
# end with exactly this simulator exit status and output. Negative tests, and
# positive tests that must also print a specific line. Without IMAGE it builds
# tests/<name>/main.c; with IMAGE it runs an image another rule builds.
function(fx1_expect_test name)
    cmake_parse_arguments(T "" "RC;REGEX;TIMEOUT_MS;IMAGE;LABEL" "ARGS;CHECK" ${ARGN})
    if(NOT T_TIMEOUT_MS)
        set(T_TIMEOUT_MS 200)
    endif()
    if(NOT T_LABEL)
        set(T_LABEL fx1_smoke)
    endif()
    if(NOT T_IMAGE)
        fx1_firmware(${name} SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/${name}/main.c)
        set(T_IMAGE ${name})
    endif()
    string(REPLACE ";" "\\;" _sim_args "${T_ARGS}")
    set(_check)
    if(T_CHECK)
        string(REPLACE ";" "\\;" _check_cmd "${T_CHECK}")
        set(_check "-DCHECK=${_check_cmd}")
    endif()
    add_test(NAME ${T_LABEL}_${name}
             COMMAND ${CMAKE_COMMAND}
                     -DSIM=$<TARGET_FILE:fx1_soc>
                     -DELF=${CMAKE_CURRENT_BINARY_DIR}/${T_IMAGE}.elf
                     "-DARGS=${_sim_args}"
                     -DTIMEOUT_MS=${T_TIMEOUT_MS}
                     -DEXPECT_RC=${T_RC}
                     "-DEXPECT_REGEX=${T_REGEX}"
                     -DLOG=${CMAKE_CURRENT_BINARY_DIR}/${name}.uart.log
                     ${_check}
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/run_expect.cmake)
    set_tests_properties(${T_LABEL}_${name} PROPERTIES TIMEOUT 300 LABELS "fx1;${T_LABEL}")
endfunction()

if(CDC_BUILD_TESTS)
    fx1_smoke_test(hello_2hart)
    fx1_smoke_test(clint_irq)
    fx1_smoke_test(isa_misa)
    fx1_smoke_test(irq_in_log)
    fx1_smoke_test(uart_access)
    fx1_smoke_test(plic_irq)
    fx1_smoke_test(bus_fault)
    fx1_smoke_test(dma_m2m)
    # Ethernet plan M2/M3: the MAC through the FX1 bus, DDR3, PLIC source 6 and
    # its write guard, on the FX1 manager (drivers/fx1_eth.c) and the portable
    # driver (components/FX1_Components/ethernet/driver). Every --eth-peer, and
    # the negative control: without the guard the LR/SC case must fail (0x81).
    set(_eth_fw_sources ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_eth.c ${_eth_drv}/src/eth_drv.c
        ${CMAKE_CURRENT_SOURCE_DIR}/freertos/rtos_libc.c)
    set(_eth_fw_includes ${CMAKE_CURRENT_SOURCE_DIR}/drivers ${_eth_drv}/include)
    set(_eth_fw_depends ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_eth.h ${_eth_drv}/include/eth_drv.h
        ${_eth_drv}/include/eth_regs.h)
    fx1_smoke_test(eth_wiring EXTRA_SOURCES ${_eth_fw_sources}
        INCLUDES ${_eth_fw_includes} ${CMAKE_CURRENT_SOURCE_DIR}/tests/atomic
        DEPENDS ${_eth_fw_depends} ${CMAKE_CURRENT_SOURCE_DIR}/tests/atomic/atomic_common.h)
    foreach(_peer loopback partner none)
        fx1_expect_test(eth_wiring_${_peer} IMAGE eth_wiring RC 0 TIMEOUT_MS 200 ARGS --eth-peer ${_peer}
            REGEX "1: CSR through the CPU.*eth peer: ${_peer}.*4: DMA through DDR3.*8: LR/SC.*9: stop/restart.*RESULT PASS")
    endforeach()
    fx1_expect_test(eth_wiring_unguarded IMAGE eth_wiring RC 1 TIMEOUT_MS 200 ARGS --eth-unguarded-dma
        REGEX "UNGUARDED.*8: RX payload written into the reserved granule: SC fails.*RESULT FAIL code=0x81")
    # Ethernet gap G1: SLVERR from the DDR3 controller on an Ethernet DMA
    # write. T (us after the CPU release) inside the 10 Mbps burst while the
    # CPU only reads: see tests/eth_ddr_slverr/main.c.
    set(FX1_ETH_SLVERR_T_US 20500 CACHE STRING "eth_ddr_slverr: --ddr3-fault time, inside the burst")
    fx1_firmware(eth_ddr_slverr SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/eth_ddr_slverr/main.c ${_eth_fw_sources}
        INCLUDES ${_eth_fw_includes} DEPENDS ${_eth_fw_depends})
    fx1_expect_test(eth_ddr_slverr IMAGE eth_ddr_slverr RC 0 TIMEOUT_MS 200
        ARGS --ddr3-ecc off --ddr3-fault ${FX1_ETH_SLVERR_T_US}:write-result:1
        REGEX "eth slverr: halted \\(bit 0 RX, bit 1 TX\\) 0x0000000[12].*eth slverr: ERRINFO 0x0000000[23].*burst frames delivered from the RX FIFO after the recovery.*RESULT PASS")
    # Ethernet gap G3 (GAPS_REVIEW GR01): CPU atomics against Ethernet DMA
    # writes, one image per cell (see tests/eth_amo/main.c): amoor.w or LR/SC
    # on the RX payload, on the RX DES0 granule, on the TX DES0 granule. A pass
    # must show a write held by the guard. Negative controls bypass the
    # Ethernet write guard: the payload cells lose the DMA write (0x20), the
    # SC cells see no reservation cancelled (0x24 on DES0), the AMO/DES0 cells
    # still pass on data (different words) but hold nothing.
    set(_eth_atomic_cells "eth_amo:0:0" "eth_sc:1:0" "eth_amo_rxdes0:0:1" "eth_sc_rxdes0:1:1"
        "eth_amo_txdes0:0:2" "eth_sc_txdes0:1:2")
    set(_eth_atomic_tests)
    foreach(_cell ${_eth_atomic_cells})
        string(REPLACE ":" ";" _cell "${_cell}")
        list(GET _cell 0 _name)
        list(GET _cell 1 _sc)
        list(GET _cell 2 _target)
        fx1_firmware(${_name} SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/eth_amo/main.c ${_eth_fw_sources}
            DEFINES ETH_AMO_SC=${_sc} ETH_AMO_TARGET=${_target}
            INCLUDES ${_eth_fw_includes} ${CMAKE_CURRENT_SOURCE_DIR}/tests/atomic
            DEPENDS ${_eth_fw_depends} ${CMAKE_CURRENT_SOURCE_DIR}/tests/atomic/atomic_common.h)
        fx1_expect_test(${_name} IMAGE ${_name} RC 0 TIMEOUT_MS 200
            REGEX "eth atomic: .* no Ethernet DMA write lost, every atomic kept.*device writes held [1-9][0-9]*.*RESULT PASS")
        if(_target STREQUAL "0")
            fx1_expect_test(${_name}_unguarded IMAGE ${_name} RC 1 TIMEOUT_MS 200
                ARGS --eth-unguarded-dma REGEX "UNGUARDED.*RESULT FAIL code=0x20")
        elseif(_sc STREQUAL "1")
            fx1_expect_test(${_name}_unguarded IMAGE ${_name} RC 1 TIMEOUT_MS 200
                ARGS --eth-unguarded-dma REGEX "UNGUARDED.*RESULT FAIL code=0x24")
        else()
            fx1_expect_test(${_name}_unguarded IMAGE ${_name} RC 0 TIMEOUT_MS 200
                ARGS --eth-unguarded-dma REGEX "UNGUARDED.*device writes held 0,.*RESULT PASS")
        endif()
        list(APPEND _eth_atomic_tests fx1_smoke_${_name} fx1_smoke_${_name}_unguarded)
    endforeach()
    fx1_expect_test(eth_amo_no_monitor IMAGE eth_amo RC 1 TIMEOUT_MS 200
        ARGS --no-exclusive-monitor REGEX "RESULT FAIL code=0x20")
    # Ethernet review: a required Ethernet test gets at most 120 s (fx1_expect_test sets 300)
    set_tests_properties(fx1_smoke_eth_wiring_loopback fx1_smoke_eth_wiring_partner fx1_smoke_eth_wiring_none
        fx1_smoke_eth_wiring_unguarded fx1_smoke_eth_ddr_slverr ${_eth_atomic_tests} fx1_smoke_eth_amo_no_monitor
        PROPERTIES TIMEOUT 120)
    # CSI-2 M5a: camera integration. Without --camera: MIPI_CSR faults, I2C0
    # present with no device, source 7 low. With --camera (a build with
    # -DFX1_BUILD_MIPI_CSI2=ON): CSR probe, I2C0 to the sensor on source 9,
    # TPG frame through MIPI_DMA on source 7, via the reference C99 driver.
    fx1_smoke_test(camera_absent TIMEOUT_MS 20)
    # FX1 NPU N1: the aperture from the CPU, present (default) and --no-npu.
    if(TARGET cdc::components::fx1_npu)
        fx1_expect_test(npu_probe RC 0 TIMEOUT_MS 20
            REGEX "npu: present, VP_ID 0x46584e50.*npu: access classes fault.*RESULT PASS")
        fx1_expect_test(npu_probe_absent IMAGE npu_probe RC 0 TIMEOUT_MS 20 ARGS --no-npu
            REGEX "npu: absent \\(--no-npu\\).*npu: absent \\(the aperture answers DECERR.*RESULT PASS")
        # Review N1: N1-E (push timeout = store access fault on a hart) and N1-B
        # (a stalled push on SYSBUS_1 does not hold CLINT/PLIC/UART for hart 1).
        fx1_expect_test(npu_bus_isolation RC 0 TIMEOUT_MS 200
            REGEX "npu: N1-E push timeout = store access fault.*npu: N1-B stalled push does not hold CLINT/PLIC/UART.*npu: ABORT, quiescent and engine idle.*RESULT PASS")
        # FX1 NPU N2: the reference driver (drivers/fx1_npu*.c, register ABI
        # components/FX1_Components/npu/include/fx1_npu/fx1_npu_regs.h) on the
        # harts: GEMM bank (polling, PLIC interrupt, mask, error), the lane-A
        # rich chain, DFC acceptance and strict refusals, refusals / busy /
        # timeout / recovery / soft reset. Outputs against the C oracle of
        # tests/npu_common (cross-checked on the host below).
        set(_npu_fw_inc ${FX1_FW_NPU_INCLUDE} ${CMAKE_CURRENT_SOURCE_DIR}/drivers ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common)
        set(_npu_fw_src ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_build.c
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_oracle.c ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_cases.c)
        set(_npu_fw_dep ${CMAKE_SOURCE_DIR}/components/FX1_Components/npu/include/fx1_npu/fx1_npu_regs.h
            ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu.h ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_oracle.h
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_cases.h ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_test.h
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_neo_gemm_words.h)
        foreach(_npu_t npu_gemm npu_rich npu_dfc npu_errors npu_two_hart)
            # 1 s of simulated time: npu_errors needs about 0.52 s (hart-side oracles).
            fx1_smoke_test(${_npu_t} TIMEOUT_MS 1000 EXTRA_SOURCES ${_npu_fw_src} INCLUDES ${_npu_fw_inc} DEPENDS ${_npu_fw_dep})
        endforeach()
        # N4: CPU atomics against NPU DMA writes on one granule (tests/npu_amo),
        # AMO and LR/SC images; a pass needs an overlap (writes held / SC
        # failures); negative controls with --npu-unguarded-dma.
        foreach(_cell npu_amo:0 npu_sc:1)
            string(REPLACE ":" ";" _cell "${_cell}")
            list(GET _cell 0 _name)
            list(GET _cell 1 _sc)
            fx1_firmware(${_name} SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_amo/main.c ${_npu_fw_src}
                DEFINES NPU_AMO_SC=${_sc} INCLUDES ${_npu_fw_inc} DEPENDS ${_npu_fw_dep})
        endforeach()
        fx1_expect_test(npu_amo IMAGE npu_amo RC 0 TIMEOUT_MS 1000
            REGEX "npu atomic: AMO against NPU writes: no NPU DMA write lost, every atomic kept.*device writes held [1-9][0-9]*.*RESULT PASS")
        fx1_expect_test(npu_sc IMAGE npu_sc RC 0 TIMEOUT_MS 1000
            REGEX "npu atomic: SC failed \\(NPU write between LR and SC\\) 0x0*[1-9a-f][0-9a-f]*.*every atomic kept.*cancelled by hart [0-9]+ by device [1-9][0-9]*.*RESULT PASS")
        fx1_expect_test(npu_amo_unguarded IMAGE npu_amo RC 0 TIMEOUT_MS 1000 ARGS --npu-unguarded-dma
            REGEX "UNGUARDED.*every atomic kept.*device writes held 0,.*RESULT PASS")
        fx1_expect_test(npu_sc_unguarded IMAGE npu_sc RC 1 TIMEOUT_MS 1000 ARGS --npu-unguarded-dma
            REGEX "UNGUARDED.*RESULT FAIL code=0x24")
        # Host: the firmware's neo_lite encoder against the drop's C++ encoder
        # (has/has_host_neo.h, read in place), word for word.
        add_executable(fx1_fw_npu_neo_encoder ${CMAKE_CURRENT_SOURCE_DIR}/host/test_npu_neo_encoder.cpp
                       ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_build.c)
        target_include_directories(fx1_fw_npu_neo_encoder PRIVATE ${_npu_fw_inc})
        target_include_directories(fx1_fw_npu_neo_encoder SYSTEM PRIVATE ${FX1_NPU_MODEL_ROOT})
        target_compile_features(fx1_fw_npu_neo_encoder PRIVATE cxx_std_17)
        target_compile_options(fx1_fw_npu_neo_encoder PRIVATE $<$<COMPILE_LANGUAGE:C>:-std=c11> -Wall -Wextra)
        add_test(NAME fx1_unit_npu_neo_encoder COMMAND fx1_fw_npu_neo_encoder)
        set_tests_properties(fx1_unit_npu_neo_encoder PROPERTIES TIMEOUT 120 LABELS "fx1;fx1_unit;npu")
        # N3: the job fixtures (host/npu_job_gen.c: the firmware's job checks,
        # builders and C oracle compiled for the host) in npu_jobs/<name>/, built
        # with fx1_all (target fx1_npu_jobs).
        add_executable(fx1_fw_npu_job_gen ${CMAKE_CURRENT_SOURCE_DIR}/host/npu_job_gen.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_job.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_build.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_oracle.c)
        target_include_directories(fx1_fw_npu_job_gen PRIVATE ${_npu_fw_inc} ${FX1_FW_MAP_INCLUDE})
        target_compile_options(fx1_fw_npu_job_gen PRIVATE -std=c11 -Wall -Wextra -Werror)
        set(FX1_NPU_JOBS_DIR ${CMAKE_CURRENT_BINARY_DIR}/npu_jobs)
        add_custom_command(OUTPUT ${FX1_NPU_JOBS_DIR}/.stamp
            COMMAND ${CMAKE_COMMAND} -E rm -rf ${FX1_NPU_JOBS_DIR}
            COMMAND fx1_fw_npu_job_gen ${FX1_NPU_JOBS_DIR}
            COMMAND ${CMAKE_COMMAND} -E touch ${FX1_NPU_JOBS_DIR}/.stamp
            DEPENDS fx1_fw_npu_job_gen
            COMMENT "FX1 NPU job fixtures in ${FX1_NPU_JOBS_DIR}")
        add_custom_target(fx1_npu_jobs DEPENDS ${FX1_NPU_JOBS_DIR}/.stamp)
        # N4: every NPU DDR region apart from every other owner's region.
        add_executable(fx1_fw_npu_map ${CMAKE_CURRENT_SOURCE_DIR}/host/test_npu_map.c)
        target_include_directories(fx1_fw_npu_map PRIVATE ${FX1_FW_MAP_INCLUDE} ${CMAKE_CURRENT_SOURCE_DIR}/demo/isp_raw_frame)
        target_compile_options(fx1_fw_npu_map PRIVATE -std=c11 -Wall -Wextra -Werror)
        add_test(NAME fx1_unit_npu_map COMMAND fx1_fw_npu_map)
        set_tests_properties(fx1_unit_npu_map PROPERTIES TIMEOUT 30 LABELS "fx1;fx1_unit;npu")
        # The firmware's job checks against corruptions of valid fixture images.
        add_executable(fx1_fw_npu_job_check ${CMAKE_CURRENT_SOURCE_DIR}/host/test_npu_job_check.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_job.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_build.c)
        target_include_directories(fx1_fw_npu_job_check PRIVATE ${_npu_fw_inc} ${FX1_FW_MAP_INCLUDE})
        target_compile_options(fx1_fw_npu_job_check PRIVATE -std=c11 -Wall -Wextra -Werror)
        add_test(NAME fx1_unit_npu_job_check COMMAND fx1_fw_npu_job_check ${FX1_NPU_JOBS_DIR})
        set_tests_properties(fx1_unit_npu_job_check PROPERTIES TIMEOUT 60 LABELS "fx1;fx1_unit;npu")
        set(_npu_jobs chain gemm dfc mixed large long busy bad_bounds bad_input)
        # Host: the driver (drivers/fx1_npu.c as C) against the SystemC clone
        # through the clone's test bench, with completions released at chosen
        # MMIO accesses (review N2 R1-R3). host/npu_shim/fx1_fw.h stands in for
        # the firmware's MMIO accessors.
        add_executable(fx1_fw_npu_driver_host ${CMAKE_CURRENT_SOURCE_DIR}/host/test_npu_driver_host.cpp
                       ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_build.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_job.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_job_run.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_oracle.c)
        target_include_directories(fx1_fw_npu_driver_host BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/host/npu_shim)
        target_include_directories(fx1_fw_npu_driver_host PRIVATE ${_npu_fw_inc}
                                   ${CMAKE_SOURCE_DIR}/components/FX1_Components/npu/tests)
        target_compile_features(fx1_fw_npu_driver_host PRIVATE cxx_std_17)
        target_compile_options(fx1_fw_npu_driver_host PRIVATE "$<$<COMPILE_LANGUAGE:C>:-std=c11;-Werror>" -Wall -Wextra
                               $<$<COMPILE_LANGUAGE:CXX>:-Wno-unused-function>)
        target_link_libraries(fx1_fw_npu_driver_host PRIVATE cdc::components::fx1_npu cdc::components::bus_system
                              cdc::components::fx1_map cdc::components::fx1_exclusive_monitor SystemC::systemc)
        foreach(_case race_rich race_rich_irq race_rich_fail race_rich_fail_irq gemm_gate gemm_gate_irq window reinit poll lock)
            add_test(NAME fx1_unit_npu_driver_${_case} COMMAND fx1_fw_npu_driver_host ${_case})
            set_tests_properties(fx1_unit_npu_driver_${_case} PROPERTIES TIMEOUT 300 LABELS "fx1;fx1_unit;npu")
        endforeach()
        # N3: every job fixture through the executor on the clone (declared
        # outcome, outputs = goldens), and stopped jobs (abort, timeout, DMA
        # error) followed by a passing run of the same job.
        foreach(_job ${_npu_jobs})
            add_test(NAME fx1_unit_npu_job_${_job} COMMAND fx1_fw_npu_driver_host job ${FX1_NPU_JOBS_DIR}/${_job})
            set_tests_properties(fx1_unit_npu_job_${_job} PROPERTIES TIMEOUT 300 LABELS "fx1;fx1_unit;npu")
        endforeach()
        foreach(_stop job_abort:long job_timeout:long job_dma_error:chain job_unsupported:gemm job_deadline0:chain job_deadline1:chain)
            string(REPLACE ":" ";" _p ${_stop})
            list(GET _p 0 _how)
            list(GET _p 1 _job)
            add_test(NAME fx1_unit_npu_${_how} COMMAND fx1_fw_npu_driver_host ${_how} ${FX1_NPU_JOBS_DIR}/${_job})
            set_tests_properties(fx1_unit_npu_${_how} PROPERTIES TIMEOUT 300 LABELS "fx1;fx1_unit;npu")
        endforeach()
        # Host: the firmware's builders + C oracle against the drop's numpy
        # reference (tools/has/ref_program.py), byte for byte. Needs numpy.
        # (no MMIO: drivers/fx1_npu.c is left out)
        add_executable(fx1_fw_npu_case_gen ${CMAKE_CURRENT_SOURCE_DIR}/host/npu_case_gen.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_build.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_oracle.c
                       ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_cases.c)
        target_include_directories(fx1_fw_npu_case_gen PRIVATE ${_npu_fw_inc})
        target_compile_options(fx1_fw_npu_case_gen PRIVATE -std=c11 -Wall -Wextra -Werror)
        find_program(FX1_PYTHON3 python3)
        if(FX1_PYTHON3)
            # Review N5 R1: the generator replaces only the files it owns.
            add_test(NAME fx1_unit_npu_job_gen_ownership
                     COMMAND ${FX1_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/host/test_npu_job_gen_ownership.py
                             $<TARGET_FILE:fx1_fw_npu_job_gen> ${FX1_NPU_JOBS_DIR}
                             ${CMAKE_CURRENT_BINARY_DIR}/npu_job_gen_ownership)
            set_tests_properties(fx1_unit_npu_job_gen_ownership PROPERTIES TIMEOUT 120 LABELS "fx1;fx1_unit;npu")
            # The SDK's register ABI page (package/docs/NPU_REGISTER_ABI.md) against the component's.
            add_test(NAME fx1_unit_npu_abi_doc_sync
                     COMMAND ${FX1_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/host/test_npu_abi_doc_sync.py
                             ${CMAKE_SOURCE_DIR}/components/FX1_Components/npu/README.md
                             ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/package/docs/NPU_REGISTER_ABI.md)
            set_tests_properties(fx1_unit_npu_abi_doc_sync PROPERTIES TIMEOUT 30 LABELS "fx1;fx1_unit;npu")
        endif()
        set(_npu_fw_numpy 1)
        if(FX1_PYTHON3)
            execute_process(COMMAND ${FX1_PYTHON3} -c "import numpy" RESULT_VARIABLE _npu_fw_numpy OUTPUT_QUIET ERROR_QUIET)
        endif()
        if(_npu_fw_numpy EQUAL 0)
            add_test(NAME fx1_regression_npu_oracle_xcheck
                     COMMAND ${FX1_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/host/npu_oracle_xcheck.py
                             $<TARGET_FILE:fx1_fw_npu_case_gen> ${FX1_NPU_MODEL_ROOT}/tools/has/ref_program.py
                             ${CMAKE_CURRENT_BINARY_DIR}/npu_oracle_xcheck)
            set_tests_properties(fx1_regression_npu_oracle_xcheck PROPERTIES TIMEOUT 300 LABELS "fx1;fx1_regression;npu")
            # N3: the rich / DFC part of each valid job fixture through ref_program.py.
            foreach(_job chain dfc mixed large long busy)
                add_test(NAME fx1_regression_npu_job_xcheck_${_job}
                         COMMAND ${FX1_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/host/npu_oracle_xcheck.py
                                 $<TARGET_FILE:fx1_fw_npu_job_gen> ${FX1_NPU_MODEL_ROOT}/tools/has/ref_program.py
                                 ${CMAKE_CURRENT_BINARY_DIR}/npu_job_xcheck/${_job} --xcheck ${_job})
                set_tests_properties(fx1_regression_npu_job_xcheck_${_job} PROPERTIES TIMEOUT 600
                                     LABELS "fx1;fx1_regression;npu")
            endforeach()
        else()
            message(STATUS "FX1 NPU: python3 with numpy not found, fx1_regression_npu_oracle_xcheck not registered")
        endif()
    else()
        fx1_expect_test(npu_probe RC 0 TIMEOUT_MS 20 REGEX "npu: not built.*npu: absent \\(the aperture.*RESULT PASS")
    endif()
    if(TARGET cdc::components::fx1_csi2_controller)
        set(_csi2_drv "${CMAKE_SOURCE_DIR}/components/FX1_Components/mipi-csi2/driver")
        fx1_firmware(camera_wiring SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_wiring/main.c
            ${_csi2_drv}/src/fx1_csi2_drv.c
            INCLUDES ${_csi2_drv}/include
            DEPENDS ${_csi2_drv}/include/fx1_csi2/fx1_csi2_drv.h ${_csi2_drv}/include/fx1_csi2/fx1_csi2_regs.h)
        fx1_expect_test(camera_wiring RC 0 REGEX "RESULT PASS" IMAGE camera_wiring
            ARGS --camera TIMEOUT_MS 20)
        fx1_expect_test(camera_wiring_q10us RC 0 REGEX "RESULT PASS" IMAGE camera_wiring
            ARGS --camera --quantum-ns 10000 TIMEOUT_MS 20)
        # CSI-2 M5b: camera smokes on the BSP drivers (fw/fx1_soc/drivers) and the
        # reference CSI-2 driver: FW -> I2C0 -> sensor -> D-PHY -> CSI-2 RX ->
        # MIPI_DMA -> DDR -> PLIC 7. One quantum each (the detailed PHY is slow).
        set(_drv ${CMAKE_CURRENT_SOURCE_DIR}/drivers)
        set(_cam ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera)
        set(_cam_sources ${_cam}/camera.c ${_drv}/fx1_i2c.c ${_drv}/fx1_ccs_sensor.c ${_drv}/fx1_csi2_hal_mmio.c
            ${_csi2_drv}/src/fx1_csi2_drv.c)
        set(_cam_includes ${_drv} ${_cam} ${_csi2_drv}/include)
        set(_cam_depends ${_cam}/camera.h ${_drv}/fx1_i2c.h ${_drv}/fx1_ccs_sensor.h ${_drv}/fx1_csi2_hal_mmio.h
            ${_csi2_drv}/include/fx1_csi2/fx1_csi2_drv.h ${_csi2_drv}/include/fx1_csi2/fx1_csi2_regs.h)
        function(fx1_camera_test name)
            cmake_parse_arguments(C "" "SOURCE;TIMEOUT_MS" "DEFINES;ARGS" ${ARGN})
            fx1_firmware(${name} SOURCES ${C_SOURCE} ${_cam_sources} DEFINES ${C_DEFINES}
                INCLUDES ${_cam_includes} DEPENDS ${_cam_depends})
            fx1_expect_test(${name} RC 0 REGEX "RESULT PASS" IMAGE ${name}
                ARGS --camera ${C_ARGS} TIMEOUT_MS ${C_TIMEOUT_MS})
            set_tests_properties(fx1_smoke_${name} PROPERTIES TIMEOUT 900)
        endfunction()
        fx1_camera_test(camera_raw10 SOURCE ${_cam}/raw.c DEFINES CAM_BITS=10 CAM_LANES=4 CAM_RAW16=0 TIMEOUT_MS 40)
        fx1_camera_test(camera_raw12 SOURCE ${_cam}/raw.c DEFINES CAM_BITS=12 CAM_LANES=2 CAM_RAW16=1 TIMEOUT_MS 40)
        fx1_camera_test(camera_recover SOURCE ${_cam}/recover.c TIMEOUT_MS 80)
        fx1_camera_test(camera_decerr SOURCE ${_cam}/decerr.c TIMEOUT_MS 40)
        # T (us after the CPU release) inside frame 2: see tests/camera/slverr.c.
        set(FX1_CAMERA_SLVERR_T_US 6200 CACHE STRING "camera_slverr: --ddr3-fault time, inside frame 2")
        fx1_camera_test(camera_slverr SOURCE ${_cam}/slverr.c TIMEOUT_MS 40
            ARGS --ddr3-ecc off --ddr3-fault ${FX1_CAMERA_SLVERR_T_US}:write-result:1)
        fx1_firmware(camera_i2c_irq SOURCES ${_cam}/i2c_irq.c ${_drv}/fx1_i2c.c ${_drv}/fx1_ccs_sensor.c
            INCLUDES ${_drv} DEPENDS ${_drv}/fx1_i2c.h ${_drv}/fx1_ccs_sensor.h)
        fx1_expect_test(camera_i2c_irq RC 0 REGEX "RESULT PASS" IMAGE camera_i2c_irq ARGS --camera TIMEOUT_MS 20)
        # CSI-2 M6a: camera -> ISP through the camera manager (fw/fx1_soc/drivers/fx1_camera),
        # NV12 checked against camera_isp_golden.h (gen_golden.py, stand-alone ISP model).
        set(_isp_root "${CMAKE_SOURCE_DIR}/components/FX1_Components/isp")
        set(_cisp ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_isp)
        set(_cisp_sources ${_cisp}/cam_isp.c ${_drv}/fx1_camera.c ${_drv}/fx1_isp_hal_mmio.c ${_drv}/fx1_i2c.c
            ${_drv}/fx1_ccs_sensor.c ${_drv}/fx1_csi2_hal_mmio.c ${_csi2_drv}/src/fx1_csi2_drv.c
            ${_isp_root}/driver/src/fx1_isp_drv.c ${_isp_root}/driver/src/fx1_isp_ingress.c)
        set(_cisp_includes ${_drv} ${_cisp} ${_csi2_drv}/include ${_isp_root}/driver/include ${_isp_root}/include)
        set(_cisp_depends ${_cisp}/cam_isp.h ${_cisp}/camera_isp_golden.h ${_drv}/fx1_camera.h ${_drv}/fx1_i2c.h
            ${_drv}/fx1_ccs_sensor.h ${_drv}/fx1_csi2_hal_mmio.h ${_drv}/fx1_isp_hal_mmio.h
            ${_csi2_drv}/include/fx1_csi2/fx1_csi2_drv.h ${_isp_root}/driver/include/fx1_isp/fx1_isp_drv.h
            ${_isp_root}/driver/include/fx1_isp/fx1_isp_ingress_drv.h)
        function(fx1_camera_isp_test name)
            cmake_parse_arguments(C "" "SOURCE;TIMEOUT_MS;LABEL" "DEFINES;ARGS" ${ARGN})
            fx1_firmware(${name} SOURCES ${C_SOURCE} ${_cisp_sources} DEFINES ${C_DEFINES}
                INCLUDES ${_cisp_includes} DEPENDS ${_cisp_depends})
            if(NOT C_LABEL)
                set(C_LABEL fx1_smoke)
            endif()
            fx1_expect_test(${name} RC 0 REGEX "RESULT PASS" IMAGE ${name} LABEL ${C_LABEL}
                ARGS --camera ${C_ARGS} TIMEOUT_MS ${C_TIMEOUT_MS})
            set_tests_properties(${C_LABEL}_${name} PROPERTIES TIMEOUT 1800)
        endfunction()
        fx1_camera_isp_test(camera_isp_raw12 SOURCE ${_cisp}/stream.c DEFINES CAM_BITS=12 TIMEOUT_MS 80)
        fx1_camera_isp_test(camera_isp_raw10 SOURCE ${_cisp}/stream.c DEFINES CAM_BITS=10 TIMEOUT_MS 80)
        # V5.4 pilot: the MAS14 continuous-clock profile (--camera-clock
        # continuous) through the detailed D-PHY; CI keeps the labelled
        # non-continuous default (P16). Same image as camera_isp_raw12.
        fx1_expect_test(camera_isp_raw12_cont IMAGE camera_isp_raw12 RC 0 LABEL fx1_regression
            REGEX "clock lane continuous \\(MAS14\\).*RESULT PASS" ARGS --camera --camera-clock continuous TIMEOUT_MS 80)
        set_tests_properties(fx1_regression_camera_isp_raw12_cont PROPERTIES TIMEOUT 3600)  # ~27 min alone (x5.6 host cost)
        set(_i 0)
        foreach(_f csi_err backpressure odma_err timeout idma_hold idma_err sensor_stop_timeout sensor_stop_nack
                   stop_held sensor_stop_budget start_fail)
            math(EXPR _i "${_i} + 1")
            fx1_camera_isp_test(camera_isp_${_f} SOURCE ${_cisp}/faults.c DEFINES CAM_FAULT=${_i} TIMEOUT_MS 80)
        endforeach()
        # Artifacts for the host (RAW, ISP input, NV12, records), checked by
        # check_artifacts.py against the sensor pattern, the golden and
        # fx1_isp_run_raw; python3 + numpy, so fx1_regression.
        foreach(_bits 12 10)
            fx1_firmware(camera_isp_art_raw${_bits} SOURCES ${_cisp}/artifacts.c ${_cisp_sources}
                DEFINES CAM_BITS=${_bits} INCLUDES ${_cisp_includes} DEPENDS ${_cisp_depends})
        endforeach()
        fx1_firmware(camera_isp_tpg4k SOURCES ${_cisp}/tpg4k.c ${_cisp_sources}
            INCLUDES ${_cisp_includes} DEPENDS ${_cisp_depends})
        fx1_firmware(camera_direct_tpg4k SOURCES ${_cisp}/tpg4k.c ${_cisp_sources} DEFINES CAM_DIRECT=1
            INCLUDES ${_cisp_includes} DEPENDS ${_cisp_depends})
        # Bandwidth benchmark (plan CSI_ISP_BW2, tests/camera_bw/bw.c): direct
        # sensor path, 30 FPS (LLP 2000 x FLL 3333 at 200 MHz), batch 4 and
        # warm-up 2 + steady 32 per format, plus a short pilot. Run with
        # --bw-report (or --bw-marker): the window marker is VP-only.
        function(fx1_camera_bw_image name)
            cmake_parse_arguments(W "" "BITS;STEADY;N;WARMUP;FLL" "" ${ARGN})
            if(NOT W_FLL)
                set(W_FLL 3333)
            endif()
            fx1_firmware(${name} SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_bw/bw.c ${_cisp_sources}
                DEFINES CAM_BITS=${W_BITS} BW_STEADY=${W_STEADY} BW_N=${W_N}u BW_WARMUP=${W_WARMUP}u BW_FLL=${W_FLL}u
                INCLUDES ${_cisp_includes} DEPENDS ${_cisp_depends})
        endfunction()
        foreach(_bits 12 10)
            fx1_camera_bw_image(camera_bw_raw${_bits}_batch BITS ${_bits} STEADY 0 N 4 WARMUP 0)
            fx1_camera_bw_image(camera_bw_raw${_bits}_steady BITS ${_bits} STEADY 1 N 32 WARMUP 2)
        endforeach()
        fx1_camera_bw_image(camera_bw_pilot BITS 12 STEADY 1 N 2 WARMUP 1)
        # M5b review F1/F2: driver budgets and abort recovery, polling and IRQ mode.
        fx1_firmware(camera_i2c_timeout SOURCES ${_cam}/i2c_timeout.c ${_drv}/fx1_i2c.c ${_drv}/fx1_ccs_sensor.c
            INCLUDES ${_drv} DEPENDS ${_drv}/fx1_i2c.h ${_drv}/fx1_ccs_sensor.h)
        fx1_expect_test(camera_i2c_timeout RC 0 REGEX "RESULT PASS" IMAGE camera_i2c_timeout ARGS --camera TIMEOUT_MS 60)
        # Direct CSI-2 -> ISP (plan DIRECT_CSI_ISP D2a): the CSI stream into the
        # ISP's stream ingress (ISP_INGRESS, 0x1105_0000), CSI RAW DMA and ISP
        # IDMA off; NV12 against the same golden as the memory path; the host
        # checks the traffic (--traffic-report: no RAW write, no IDMA read).
        set(_cdir ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_direct)
        # SOURCE: direct.c (D2a) or recover.c (D2b); ARGS: extra fx1_soc options
        # (fault injection); MIPI_WINDOWS LO:HI ...: direct + RAW dump, the CSI
        # RAW DMA may write only inside these (counted per transaction by the
        # MIPI_DMA counter, --traffic-window; D2b review F2); MIPI_ERRORS: the
        # write errors injected with --csi-dma-fault (D2b review F1; default 0).
        # The checker still refuses any ISP IDMA traffic.
        # RAW sentinel (review D4 F1): the counters see three masters only, so
        # every direct test also loads a pattern into the whole firmware RAW
        # region (FX1_FW_RAW_BUF_BASE .. FX1_FW_YUV_BUF_BASE, fx1/fx1_memory_map.h)
        # and the checker requires it unchanged after the run, whoever writes
        # (CPU, SYS_DMA, any DMA), except inside the MIPI_WINDOWS of a RAW dump.
        set(_raw_base 0x81000000)
        set(_raw_size 0x7000000)
        set(_raw_pattern ${CMAKE_CURRENT_BINARY_DIR}/raw_sentinel.bin)
        if(FX1_PYTHON3)
            add_custom_command(OUTPUT ${_raw_pattern}
                COMMAND ${FX1_PYTHON3} ${_cdir}/raw_sentinel.py make ${_raw_pattern} ${_raw_size}
                DEPENDS ${_cdir}/raw_sentinel.py
                COMMENT "fx1 fw: RAW sentinel pattern (112 MiB)" VERBATIM)
            add_custom_target(fx1_raw_sentinel ALL DEPENDS ${_raw_pattern})
        endif()
        function(fx1_camera_direct_test name)
            cmake_parse_arguments(C "" "TIMEOUT_MS;LABEL;ODMA_HI;SOURCE;MIPI_ERRORS;ODMA_ERRORS" "DEFINES;ARGS;MIPI_WINDOWS" ${ARGN})
            if(NOT C_SOURCE)
                set(C_SOURCE ${_cdir}/direct.c)
            endif()
            fx1_firmware(${name} SOURCES ${C_SOURCE} ${_cdir}/direct_common.c ${_cisp_sources}
                DEFINES ${C_DEFINES} INCLUDES ${_cdir} ${_cisp_includes}
                DEPENDS ${_cdir}/direct_common.h ${_cisp_depends}
                        ${_isp_root}/driver/include/fx1_isp/fx1_isp_ingress_drv.h)
            if(NOT C_LABEL)
                set(C_LABEL fx1_smoke)
            endif()
            set(_check)
            if(FX1_PYTHON3)
                set(_check CHECK ${FX1_PYTHON3} ${_cdir}/check_direct_traffic.py --odma-lo 0x88000000
                    --odma-hi ${C_ODMA_HI})
                foreach(_w IN LISTS C_MIPI_WINDOWS)
                    list(APPEND _check --mipi-window ${_w})
                endforeach()
                if(C_MIPI_ERRORS)
                    list(APPEND _check --mipi-errors ${C_MIPI_ERRORS})
                endif()
                if(C_ODMA_ERRORS)
                    list(APPEND _check --odma-errors ${C_ODMA_ERRORS})
                endif()
                set(_raw_dump ${CMAKE_CURRENT_BINARY_DIR}/${name}.raw_sentinel.bin)
                list(APPEND _check --raw-base ${_raw_base} --raw-size ${_raw_size} --raw-pattern ${_raw_pattern}
                    --raw-dump ${_raw_dump})
                list(APPEND C_ARGS --load ${_raw_base}:${_raw_pattern} --dump ${_raw_base}:${_raw_size}:${_raw_dump})
            endif()
            foreach(_w IN LISTS C_MIPI_WINDOWS)
                list(APPEND C_ARGS --traffic-window MIPI_DMA:${_w})
            endforeach()
            fx1_expect_test(${name} RC 0 REGEX "RESULT PASS" IMAGE ${name} LABEL ${C_LABEL}
                ARGS --camera --traffic-report ${CMAKE_CURRENT_BINARY_DIR}/${name}.traffic.txt ${C_ARGS}
                TIMEOUT_MS ${C_TIMEOUT_MS} ${_check})
            set_tests_properties(${C_LABEL}_${name} PROPERTIES TIMEOUT 1800)
        endfunction()
        fx1_camera_direct_test(camera_direct_raw12 DEFINES CAM_BITS=12 TIMEOUT_MS 60 ODMA_HI 0x8803ffff)
        fx1_camera_direct_test(camera_direct_raw10 DEFINES CAM_BITS=10 TIMEOUT_MS 60 ODMA_HI 0x8803ffff)
        # V5.4 pilot: the direct path on the continuous-clock profile (same image).
        fx1_expect_test(camera_direct_raw12_cont IMAGE camera_direct_raw12 RC 0 LABEL fx1_regression
            REGEX "clock lane continuous \\(MAS14\\).*RESULT PASS" ARGS --camera --camera-clock continuous TIMEOUT_MS 60)
        set_tests_properties(fx1_regression_camera_direct_raw12_cont PROPERTIES TIMEOUT 3600)  # ~20 min alone (x5.2 host cost)
        fx1_camera_direct_test(camera_direct_held_outputs DEFINES CAM_BITS=12 CAM_CASE=1 CAM_FRAMES=4 TIMEOUT_MS 120
            ODMA_HI 0x8803ffff LABEL fx1_regression)
        fx1_camera_direct_test(camera_direct_isp_pause DEFINES CAM_BITS=12 CAM_CASE=2 CAM_FRAMES=4 TIMEOUT_MS 120
            ODMA_HI 0x8803ffff LABEL fx1_regression)
        fx1_camera_direct_test(camera_direct_tpg640 DEFINES CAM_TPG=1 CAM_FRAMES=2 TIMEOUT_MS 1000 ODMA_HI 0x881fffff)
        # The fault indices count every MIPI_DMA write, metadata records included
        # (IP 1.2.0: one record write after the 32 lines of each claimed capture):
        # 109 = 3 x 33 + 10 and 43 = 33 + 10 both hit line 9 of the target capture.
        # D2b (recover.c): direct + concurrent RAW dump into the two CSI sides
        # (0x8100_0000, 0x8101_0000), CSI faults, resets, recovery. IP 1.2.0
        # layout (MAS14 Table 6-74, R = 4 KiB, M = 0x80): per side, the RAW ch0
        # region B..B+R-1 and the metadata ch0 region B+2R..B+2R+M-1 (the
        # record); the ch1 regions are reserved and must stay untouched.
        set(_dump MIPI_WINDOWS 0x81000000:0x81000fff 0x81002000:0x8100207f
                               0x81010000:0x81010fff 0x81012000:0x8101207f)
        fx1_camera_direct_test(camera_direct_dump_wrap SOURCE ${_cdir}/recover.c DEFINES CAM_CASE=10 CAM_FRAME_LENGTH=800u
            TIMEOUT_MS 120 ODMA_HI 0x8803ffff ${_dump} ARGS --camera-frame-id-preset 16381)
        fx1_camera_direct_test(camera_direct_dump_faults SOURCE ${_cdir}/recover.c DEFINES CAM_CASE=11 CAM_FRAME_LENGTH=800u
            TIMEOUT_MS 250 ODMA_HI 0x8803ffff ${_dump} MIPI_ERRORS 1 ARGS --csi-dma-fault write-error:109 LABEL fx1_regression)
        fx1_camera_direct_test(camera_direct_dump_release_error SOURCE ${_cdir}/recover.c DEFINES CAM_CASE=12 CAM_FRAME_LENGTH=800u
            TIMEOUT_MS 200 ODMA_HI 0x8803ffff ${_dump} MIPI_ERRORS 1 ARGS --csi-dma-fault write-error:43 LABEL fx1_regression)
        fx1_camera_direct_test(camera_direct_dump_stall SOURCE ${_cdir}/recover.c DEFINES CAM_CASE=13 CAM_FRAME_LENGTH=800u
            TIMEOUT_MS 320 ODMA_HI 0x8803ffff ${_dump} LABEL fx1_regression)
        fx1_camera_direct_test(camera_direct_sensor_faults SOURCE ${_cdir}/recover.c DEFINES CAM_CASE=20 CAM_FRAME_LENGTH=800u
            TIMEOUT_MS 200 ODMA_HI 0x8803ffff LABEL fx1_regression
            ARGS --camera-fault 3:crc:10 --camera-fault 5:crc:31 --camera-fault 7:no-fe)
        fx1_camera_direct_test(camera_direct_csi_reset SOURCE ${_cdir}/recover.c DEFINES CAM_CASE=21 CAM_FRAME_LENGTH=800u
            TIMEOUT_MS 200 ODMA_HI 0x8803ffff LABEL fx1_regression)
        fx1_camera_direct_test(camera_direct_core_disable SOURCE ${_cdir}/recover.c DEFINES CAM_CASE=22 CAM_FRAME_LENGTH=800u
            TIMEOUT_MS 160 ODMA_HI 0x8803ffff LABEL fx1_regression)
        # D3 (manager.c): the camera manager's direct path (cfg.path), RAW12 / RAW10
        # through the PHY, TPG 640, path switch memory <-> direct, held outputs,
        # ODMA error recovery, sensor stop failure (ESENSOR).
        set(_mgr SOURCE ${_cdir}/manager.c ODMA_HI 0x8803ffff)
        fx1_camera_direct_test(camera_mgr_direct_raw12 ${_mgr} DEFINES CAM_CASE=30 CAM_BITS=12 TIMEOUT_MS 120)
        fx1_camera_direct_test(camera_mgr_direct_raw10 ${_mgr} DEFINES CAM_CASE=30 CAM_BITS=10 TIMEOUT_MS 120)
        fx1_camera_direct_test(camera_mgr_direct_held_outputs ${_mgr} DEFINES CAM_CASE=32 TIMEOUT_MS 250 LABEL fx1_regression)
        fx1_camera_direct_test(camera_mgr_direct_tpg640 SOURCE ${_cdir}/manager.c ODMA_HI 0x881fffff DEFINES CAM_CASE=33
            TIMEOUT_MS 1000)
        # The traffic counter is ODMA's first hop (review BW1 F2): the injected error is counted.
        fx1_camera_direct_test(camera_mgr_direct_odma_err ${_mgr} DEFINES CAM_CASE=34 TIMEOUT_MS 200 LABEL fx1_regression
            ODMA_ERRORS 1 ARGS --isp-dma-fault odma-error:106)
        fx1_camera_direct_test(camera_mgr_direct_sensor_stop ${_mgr} DEFINES CAM_CASE=35 TIMEOUT_MS 250 LABEL fx1_regression)
        fx1_camera_direct_test(camera_mgr_direct_sensor_faults ${_mgr} DEFINES CAM_CASE=36 TIMEOUT_MS 200 LABEL fx1_regression
            ARGS --camera-fault 3:crc:10 --camera-fault 5:no-fe)
        fx1_camera_direct_test(camera_mgr_direct_sensor_lost ${_mgr} DEFINES CAM_CASE=37 TIMEOUT_MS 250 LABEL fx1_regression)
        fx1_camera_direct_test(camera_mgr_direct_start_fail ${_mgr} DEFINES CAM_CASE=38 TIMEOUT_MS 250 LABEL fx1_regression)
        # Review D3 F1 / F2: a capture without terminal at stop; output ownership after an ODMA recovery.
        fx1_camera_direct_test(camera_mgr_direct_stop_no_fe ${_mgr} DEFINES CAM_CASE=39 TIMEOUT_MS 250 LABEL fx1_regression
            ARGS --camera-fault 1:no-fe --camera-fault 5:no-fe)
        fx1_camera_direct_test(camera_mgr_direct_odma_err_held ${_mgr} DEFINES CAM_CASE=40 TIMEOUT_MS 250 LABEL fx1_regression
            ODMA_ERRORS 1 ARGS --isp-dma-fault odma-error:106)
        # Re-review D3 R1: stop pending (test-only ingress HAL fault), TPG 640 as camera_mgr_direct_tpg640.
        fx1_camera_direct_test(camera_mgr_direct_stop_pending SOURCE ${_cdir}/manager.c ODMA_HI 0x881fffff
            DEFINES CAM_CASE=41 TIMEOUT_MS 1000 LABEL fx1_regression)
        # Path switch: the memory phases use the CSI RAW DMA and the ISP IDMA, no direct-only traffic check.
        fx1_firmware(camera_mgr_path_switch SOURCES ${_cdir}/manager.c ${_cisp_sources} DEFINES CAM_CASE=31
            INCLUDES ${_cdir} ${_cisp_includes} DEPENDS ${_cisp_depends})
        fx1_expect_test(camera_mgr_path_switch RC 0 REGEX "RESULT PASS" IMAGE camera_mgr_path_switch LABEL fx1_regression
            ARGS --camera TIMEOUT_MS 300)
        set_tests_properties(fx1_regression_camera_mgr_path_switch PROPERTIES TIMEOUT 1800)
        # D2b fault options: malformed or without --camera, refused before the run (exit 4).
        foreach(_c "camera_fault_frame0|--camera\\;--camera-fault\\;0:crc"
                   "camera_fault_kind|--camera\\;--camera-fault\\;3:ecc"
                   "camera_fault_no_fe_line|--camera\\;--camera-fault\\;3:no-fe:2"
                   "camera_frame_id_range|--camera\\;--camera-frame-id-preset\\;16384"
                   "csi_dma_fault_zero|--camera\\;--csi-dma-fault\\;write-error:0"
                   "csi_dma_fault_no_camera|--csi-dma-fault\\;write-error:5"
                   "camera_fault_no_camera|--camera-fault\\;3:crc"
                   "traffic_window_no_report|--camera\\;--traffic-window\\;MIPI_DMA:0x81000000:0x81000fff"
                   "traffic_window_reversed|--camera\\;--traffic-report\\;tw.txt\\;--traffic-window\\;MIPI_DMA:0x2000:0x1000"
                   "traffic_window_mipi_no_camera|--traffic-report\\;tw.txt\\;--traffic-window\\;MIPI_DMA:0x81000000:0x81000fff")
            string(REPLACE "|" ";" _c "${_c}")
            list(GET _c 0 _n)
            list(GET _c 1 _a)
            string(REPLACE "\\;" ";" _a "${_a}")
            fx1_expect_test(${_n}_refused IMAGE camera_wiring RC 4 ARGS ${_a} REGEX "usage: fx1_soc" TIMEOUT_MS 20)
        endforeach()
        # A RAW fixture that cannot hold samples is refused before the run (exit 3).
        file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/camera_raw_odd.raw "B")
        fx1_expect_test(camera_raw_invalid RC 3 REGEX "RAW file .*camera_raw_odd.raw has 1 bytes"
            IMAGE camera_wiring ARGS --camera --camera-raw ${CMAKE_CURRENT_BINARY_DIR}/camera_raw_odd.raw TIMEOUT_MS 20)
    endif()
    # ISP through the reference C99 driver over the generated fixture.
    set(_isp "${CMAKE_SOURCE_DIR}/components/FX1_Components/isp")
    set(_isp_dir ${CMAKE_CURRENT_SOURCE_DIR}/tests/isp_stream)
    set(_isp_sources ${_isp_dir}/isp_common.c ${_isp}/driver/src/fx1_isp_drv.c)
    set(_isp_includes ${_isp}/driver/include ${_isp}/include ${_isp_dir})
    set(_isp_depends ${_isp_dir}/isp_fixture.h ${_isp_dir}/isp_common.h
        ${_isp}/driver/include/fx1_isp/fx1_isp_drv.h ${_isp}/include/fx1_isp/fx1_isp_csr.h)
    foreach(variant basic gtm_auto backlog)
        set(_isp_defines ISP_FX_PROFILE=0 ISP_FX_BACKLOG=0)
        if(variant STREQUAL "gtm_auto")
            set(_isp_defines ISP_FX_PROFILE=1 ISP_FX_BACKLOG=0)
        elseif(variant STREQUAL "backlog")
            set(_isp_defines ISP_FX_PROFILE=0 ISP_FX_BACKLOG=1)
        endif()
        fx1_smoke_test(isp_stream_${variant} TIMEOUT_MS 1000
            SOURCE ${_isp_dir}/main.c EXTRA_SOURCES ${_isp_sources}
            DEFINES ${_isp_defines} INCLUDES ${_isp_includes} DEPENDS ${_isp_depends})
    endforeach()
    fx1_smoke_test(isp_frame_id TIMEOUT_MS 1000
        SOURCE ${_isp_dir}/frame_id.c EXTRA_SOURCES ${_isp_sources}
        INCLUDES ${_isp_includes} DEPENDS ${_isp_depends})
    # CSR/MAS 07/10 (ISP update U6): frame metadata, AWB result ownership with
    # drops, an AWB lease across a DMA soft reset, Resizer from the first
    # frame and a mode switch while streaming (648x368 frames: longer run).
    fx1_smoke_test(isp_mas0710 TIMEOUT_MS 5000
        SOURCE ${_isp_dir}/isp_mas0710.c EXTRA_SOURCES ${_isp_sources}
        INCLUDES ${_isp_includes} DEPENDS ${_isp_depends})

    # Plan C7: LR/SC reservations and AMO exclusion against the other hart,
    # SYS_DMA and ISP ODMA (platform exclusive monitor).
    set(_at_dir ${CMAKE_CURRENT_SOURCE_DIR}/tests/atomic)
    fx1_smoke_test(lrsc_masters TIMEOUT_MS 200
        SOURCE ${_at_dir}/lrsc_masters.c EXTRA_SOURCES ${_at_dir}/atomic_common.c ${_isp_sources}
        INCLUDES ${_at_dir} ${_isp_includes} DEPENDS ${_at_dir}/atomic_common.h ${_isp_depends})
    fx1_firmware(amo_dma SOURCES ${_at_dir}/amo_dma.c ${_at_dir}/atomic_common.c
        INCLUDES ${_at_dir} DEPENDS ${_at_dir}/atomic_common.h)
    fx1_firmware(spinlock_2hart SOURCES ${_at_dir}/spinlock_2hart.c
        INCLUDES ${_at_dir} DEPENDS ${_at_dir}/atomic_common.h)
    foreach(quantum 1000 10000)
        # A pass must also show that an overlap happened (see the sources).
        fx1_expect_test(amo_dma_q${quantum}ns IMAGE amo_dma RC 0 TIMEOUT_MS 200
            ARGS --quantum-ns ${quantum}
            REGEX "device writes held [1-9][0-9]*.*RESULT PASS")
        fx1_expect_test(spinlock_2hart_q${quantum}ns IMAGE spinlock_2hart RC 0 TIMEOUT_MS 2000
            ARGS --quantum-ns ${quantum} LABEL fx1_regression
            REGEX "cancelled by hart [1-9][0-9]*.*RESULT PASS")
    endforeach()
    # Plan P5: error and reset recovery through the reference drivers.
    set(_rec_dir ${CMAKE_CURRENT_SOURCE_DIR}/tests/recovery)
    fx1_smoke_test(isp_recovery TIMEOUT_MS 1000
        SOURCE ${_rec_dir}/isp_recovery.c EXTRA_SOURCES ${_isp_sources}
        INCLUDES ${_isp_includes} DEPENDS ${_isp_depends})
    fx1_smoke_test(dma_recovery TIMEOUT_MS 200 SOURCE ${_rec_dir}/dma_recovery.c)
    # ISP RAW-frame demo (platforms/fx1_soc/demo/run_isp_demo.py): host-loaded
    # RAW, profile and job descriptor; not a gate test (it needs a RAW frame).
    set(_demo_dir ${CMAKE_CURRENT_SOURCE_DIR}/demo/isp_raw_frame)
    fx1_firmware(isp_demo SOURCES ${_demo_dir}/main.c ${_isp}/driver/src/fx1_isp_drv.c
        INCLUDES ${_isp}/driver/include ${_isp}/include ${_demo_dir}
        DEPENDS ${_demo_dir}/isp_demo_job.h ${_demo_dir}/isp_demo_setup.h ${_isp}/driver/include/fx1_isp/fx1_isp_drv.h
                ${_isp}/include/fx1_isp/fx1_isp_csr.h)
    # Optional: the demo on a real RAW frame as a test, outside the gate (label
    # fx1_demo). Point FX1_DEMO_RAW at a BGGR 2688x1520 le16_raw10_msb frame
    # (e.g. the dataset's outdoor1); the NV12 must equal the stand-alone model's.
    set(FX1_DEMO_RAW "" CACHE FILEPATH "RAW frame for the optional fx1_demo_isp_raw test")
    find_program(FX1_PYTHON3 python3)
    if(FX1_DEMO_RAW AND EXISTS "${FX1_DEMO_RAW}" AND FX1_PYTHON3)
        add_test(NAME fx1_demo_isp_raw
                 COMMAND ${FX1_PYTHON3} ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/run_isp_demo.py
                         --raw ${FX1_DEMO_RAW} --build-dir ${CMAKE_BINARY_DIR}
                         --out ${CMAKE_CURRENT_BINARY_DIR}/isp_demo)
        set_tests_properties(fx1_demo_isp_raw PROPERTIES TIMEOUT 600 LABELS "fx1_demo"
            PASS_REGULAR_EXPRESSION "result +MATCH")
    endif()
    # fx1_soc --dump-isp-demosaic refuses a directory in use before the run (exit 4).
    fx1_expect_test(isp_demosaic_dir_refused IMAGE hello_2hart RC 4
        ARGS --dump-isp-demosaic ${CMAKE_CURRENT_SOURCE_DIR} REGEX "is not empty")
    # G6: UART RX from the host (--uart0-rx-file), polled and interrupt-driven.
    fx1_firmware(uart_rx SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/uart_rx/main.c)
    foreach(quantum 1000 10000)
        fx1_expect_test(uart_rx_q${quantum}ns IMAGE uart_rx RC 0 TIMEOUT_MS 300
            ARGS --quantum-ns ${quantum} --uart0-rx-file ${CMAKE_CURRENT_SOURCE_DIR}/tests/uart_rx/input.txt
            REGEX "got poll: \\[poll line\\].*got irq: \\[irq line\\].*RESULT PASS")
    endforeach()
    # G6: FreeRTOS V11.2.0 + UART CLI on hart 0 (AMP), boot IP check on hart 1.
    set(_rtos_dir ${CMAKE_CURRENT_SOURCE_DIR}/freertos)
    # third_party/ is gitignored: the kernel is fetched at its pin by
    # tools/third_party/setup_third_party.sh. Check here, so a fresh clone
    # fails at configure with the fix instead of at build with a missing file.
    set(FX1_FREERTOS_KERNEL_DIR ${CMAKE_SOURCE_DIR}/third_party/FreeRTOS-Kernel CACHE PATH
        "FreeRTOS-Kernel V11.2.0 checkout for the fx1_soc FreeRTOS CLI image")
    set(_kernel ${FX1_FREERTOS_KERNEL_DIR})
    set(_kernel_version "")
    if(EXISTS ${_kernel}/include/task.h)
        file(STRINGS ${_kernel}/include/task.h _kernel_version
             REGEX "^#define tskKERNEL_VERSION_NUMBER +\"V11\\.2\\.0\"")
    endif()
    if(NOT _kernel_version OR NOT EXISTS ${_kernel}/portable/GCC/RISC-V/portASM.S)
        message(FATAL_ERROR "fx1_soc firmware: FreeRTOS-Kernel V11.2.0 not found in ${_kernel}. "
                            "Run tools/third_party/setup_third_party.sh once (it pins 0adc196, V11.2.0), "
                            "or set FX1_FREERTOS_KERNEL_DIR.")
    endif()
    set(_rtos_sources
        ${_rtos_dir}/main.c ${_rtos_dir}/rtos_bsp.c ${_rtos_dir}/rtos_libc.c ${_rtos_dir}/cli.c
        ${_rtos_dir}/hwcheck.c ${_rtos_dir}/cmd_fpu.c ${_rtos_dir}/cmd_dma.c ${_rtos_dir}/cmd_isp.c
        ${_rtos_dir}/cmd_isp_stream.c
        ${_rtos_dir}/cmd_eth.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_eth.c ${_eth_drv}/src/eth_drv.c
        ${_rtos_dir}/probe.S
        ${_kernel}/tasks.c ${_kernel}/queue.c ${_kernel}/list.c
        ${_kernel}/portable/MemMang/heap_4.c
        ${_kernel}/portable/GCC/RISC-V/port.c ${_kernel}/portable/GCC/RISC-V/portASM.S
        ${_isp_dir}/isp_common.c ${_isp}/driver/src/fx1_isp_drv.c
        # NPU (plan FX1_NPU_V47 N3): the `npu` commands, the driver, the job
        # format and executor, the selftest cases and C oracle. Built always: at
        # run time the NPU task finds the NPU absent (--no-npu, not built).
        ${_rtos_dir}/cmd_npu.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu.c
        ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_build.c ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_job.c
        ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_job_run.c ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_oracle.c
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_cases.c)
    set(_rtos_includes ${_rtos_dir} ${_kernel}/include ${_kernel}/portable/GCC/RISC-V
        ${_isp_includes} ${_demo_dir} ${CMAKE_CURRENT_SOURCE_DIR}/drivers ${_eth_drv}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common)
    file(GLOB _rtos_headers ${_rtos_dir}/*.h)
    set(_rtos_depends ${_rtos_headers} ${_isp_depends} ${_demo_dir}/isp_demo_job.h ${_demo_dir}/isp_demo_setup.h
        ${_eth_fw_depends} ${FX1_FW_MAP_INCLUDE}/fx1/fx1_isp_stream.h
        ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu.h ${CMAKE_CURRENT_SOURCE_DIR}/drivers/fx1_npu_job.h
        ${FX1_FW_NPU_INCLUDE}/fx1_npu/fx1_npu_regs.h ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_cases.h
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/npu_common/npu_oracle.h)
    # The upstream RV32 port casts the uint64_t mtimecmp base to a pointer
    # (port.c, vPortSetupTimerInterrupt); harmless below 4 GiB, but -Werror.
    set(_rtos_cflags -Wno-int-to-pointer-cast)
    # CSI-2 M6b: with the camera build, the `camera` commands (camera manager
    # and drivers, fw/fx1_soc/drivers) and the boot check of CSI-2 RX / I2C0 /
    # sensor; at run time without --camera they report the camera absent.
    set(_rtos_defines "")
    if(TARGET cdc::components::fx1_csi2_controller)
        set(_rdrv ${CMAKE_CURRENT_SOURCE_DIR}/drivers)
        set(_rcsi2 ${CMAKE_SOURCE_DIR}/components/FX1_Components/mipi-csi2/driver)
        set(_rcisp ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_isp)
        list(APPEND _rtos_sources ${_rtos_dir}/cmd_camera.c ${_rdrv}/fx1_camera.c ${_rdrv}/fx1_isp_hal_mmio.c
            ${_rdrv}/fx1_i2c.c ${_rdrv}/fx1_ccs_sensor.c ${_rdrv}/fx1_csi2_hal_mmio.c ${_rcsi2}/src/fx1_csi2_drv.c
            ${CMAKE_SOURCE_DIR}/components/FX1_Components/isp/driver/src/fx1_isp_ingress.c)
        list(APPEND _rtos_includes ${_rdrv} ${_rcsi2}/include ${_rcisp})
        file(GLOB _rdrv_headers ${_rdrv}/*.h)
        list(APPEND _rtos_depends ${_rdrv_headers} ${_rcisp}/camera_isp_golden.h
            ${_rcsi2}/include/fx1_csi2/fx1_csi2_drv.h ${_rcsi2}/include/fx1_csi2/fx1_csi2_regs.h)
        set(_rtos_defines FX1_FW_HAS_CAMERA)
    endif()
    fx1_firmware(freertos_cli SOURCES ${_rtos_sources} CFLAGS ${_rtos_cflags} DEFINES ${_rtos_defines}
        INCLUDES ${_rtos_includes} DEPENDS ${_rtos_depends})
    fx1_firmware(freertos_cli_hwfail SOURCES ${_rtos_sources} DEFINES HWCHECK_INJECT_FAILURE ${_rtos_defines}
        CFLAGS ${_rtos_cflags} INCLUDES ${_rtos_includes} DEPENDS ${_rtos_depends})
    if(TARGET cdc::components::fx1_csi2_controller)
        # Test image (M6b review F1): the I2C host lost once between configure
        # and stream-on inside `camera start`.
        # Also (M6b re-review F2): a TPG 4K frame's NV12 CRC taken as the golden
        # (minutes on the simulated CPU) for the mixed CRC / spot-check session.
        fx1_firmware(freertos_cli_camfault SOURCES ${_rtos_sources}
            DEFINES CAMERA_TEST_STREAM_ON_FAULT CAMERA_TEST_FAST_CRC ${_rtos_defines}
            CFLAGS ${_rtos_cflags} INCLUDES ${_rtos_includes} DEPENDS ${_rtos_depends})
    endif()
    # Console input at the 115200 8N1 character time (87 us), starting 60 ms
    # after CPU release. Since the harts fetch from the DDR3 controller, the
    # boot (hart 1's IP check) takes about 26 ms and a CLI line printed with
    # interrupts masked outlasts 16 RX characters at the default 10 us pacing:
    # the 16-entry RX FIFO overruns (DDR3 decision log VPL-49).
    set(_rtos_rx --uart0-rx-byte-us 87)
    foreach(quantum 1000 10000)
        fx1_expect_test(freertos_cli_q${quantum}ns IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --quantum-ns ${quantum} --uart0-rx-file ${_rtos_dir}/tests/cli_smoke.txt
                 --uart0-rx-delay-us 60000 ${_rtos_rx}
            REGEX "total: [0-9]+ checks, 0 failures -> PASS.*root@fx1:~# .*fpu context switch: PASS.*dma copy: PASS.*isp 8-frame fixture: PASS.*isp 8-frame fixture \\(profile mode\\): PASS.*nosuchcommand: unknown command.*selftest: PASS.*poweroff: 0 failed.*RESULT PASS")
    endforeach()
    # Ethernet plan M4/M5: the `eth` commands on the service task. Nominal with
    # every --eth-peer; faults (test image: a DMA access past the DDR aperture
    # on TX, then on RX) with recovery; background traffic with a payload check
    # while SYS_DMA and the ISP run, then 10 stop/start cycles (required); the
    # same at 100 cycles twice (fx1_stress, not required).
    fx1_firmware(freertos_cli_ethfault SOURCES ${_rtos_sources} DEFINES FX1_ETH_TEST_FAULTS ${_rtos_defines}
        CFLAGS ${_rtos_cflags} INCLUDES ${_rtos_includes} DEPENDS ${_rtos_depends})
    set(_eth_rx --uart0-rx-delay-us 60000 ${_rtos_rx})
    set(_eth_nominal "eth: uninitialized.*eth probe: PASS.*eth start: OK in [0-9]+ us, state running.*eth start: OK \\(already running, nothing done\\).*eth send: 20 x 1514 bytes queued, 0 refused, @BACK@ received back.*eth mdio read 1.2: 0x00000007.*eth mdio write 1.0: refused: BMCR.*eth mdio read 9.2: EMDIO.*eth mdio: PHY and register are 0..31.*eth send: LEN 60..1514.*usage: eth .*eth tx ring at .*ETH_ID +0x11030000  0x45544801.*eth stats .*tx pkts 20 .*eth stop: OK in [0-9]+ us, state stopped.*eth stop: OK \\(not running, nothing done\\).*eth mdio write 1.0: 0x00003100.*eth recover: OK.*eth start: OK in .*eth selftest: PHY loopback, 60/61/512/1514 bytes: 100 Mbps ok, 10 Mbps ok, interrupt path ok.*eth selftest: PASS.*eth cycle: 10/10 stop/start cycles.*eth cycle: PASS.*eth stats: cleared.*selftest: PASS.*poweroff: 0 failed.*RESULT PASS")
    foreach(_peer loopback partner none)
        if(_peer STREQUAL "none")
            string(REPLACE "@BACK@" "0" _re "${_eth_nominal}")
            string(REPLACE "eth probe: PASS" "link down.*eth probe: PASS" _re "${_re}")
        else()
            string(REPLACE "@BACK@" "20" _re "${_eth_nominal}")
            string(REPLACE "eth probe: PASS" "link up.*eth probe: PASS" _re "${_re}")
        endif()
        fx1_expect_test(freertos_cli_eth_${_peer} IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --eth-peer ${_peer} --uart0-rx-file ${_rtos_dir}/tests/cli_eth.txt ${_eth_rx}
            REGEX "${_re}")
    endforeach()
    fx1_expect_test(freertos_cli_eth_fault IMAGE freertos_cli_ethfault RC 0 TIMEOUT_MS 3000
        ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_eth_fault.txt ${_eth_rx}
        REGEX "eth fault: TX descriptor past the DDR aperture queued.*errors: halted tx, last TX ERRINFO 0x00000013.*eth send: 0 x 100 bytes queued, 1 refused \\(ESTATE\\).*eth recover: OK in [0-9]+ us, TX state running.*eth send: 3 x 200 bytes queued, 0 refused, 3 received back.*eth fault: RX buffer past the DDR aperture.*eth send: 1 x 100 bytes queued, 0 refused, 0 received back.*errors: halted rx, .*last RX ERRINFO 0x00000013.*eth recover: OK in [0-9]+ us, RX state running.*eth send: 3 x 200 bytes queued, 0 refused, 3 received back.*halts tx 1 rx 1 .*recoveries 2.*eth fault: TX_TOO_LONG frame, then a TX descriptor past the DDR aperture, queued.*errors: halted tx.*eth send: 0 x 100 bytes queued, 1 refused \\(ESTATE\\).*eth recover: OK in [0-9]+ us, TX state running.*eth send: 3 x 200 bytes queued, 0 refused, 3 received back.*halts tx 2 rx 1 soft-errors [01] recoveries 3 .*poweroff: 0 failed.*RESULT PASS")
    fx1_expect_test(freertos_cli_eth_load IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
        ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_eth_load.txt ${_eth_rx}
        REGEX "eth load: started.*dma copy: PASS.*eth mdio read 1.1: 0x0000782d.*isp 8-frame fixture: PASS.*eth mdio read 1.2: 0x00000007.*dma copy: PASS.*eth: running.*eth load: sent [1-9][0-9]*, received [1-9][0-9]*, payload errors 0, refused [0-9]+.*eth load: PASS.*eth cycle: 10/10.*eth cycle: PASS.*poweroff: 0 failed.*RESULT PASS")
    # Ethernet review ER01/ER02 (F08 on FX1): every DES0 write-back held 8 ms
    # (--eth-wb-delay-us). A frame whose write-back commits after the 2 ms
    # deadline is still taken with no further interrupt; a TX data error is
    # halting from ERR on (submit refused while HALTED is still 0), recovered
    # once HALTED came.
    fx1_expect_test(freertos_cli_eth_wbdelay IMAGE freertos_cli_ethfault RC 0 TIMEOUT_MS 3000
        ARGS --eth-wb-delay-us 8000 --uart0-rx-file ${_rtos_dir}/tests/cli_eth_wbdelay.txt ${_eth_rx}
        REGEX "DES0 write-backs held 8000 us \\(fault injection\\).*eth send: 1 x 100 bytes queued, 0 refused, 0 received back.*eth wait: 30 ms.*driver: tx 1 rx 1 .*halts tx 0 rx 0 soft-errors 0 .*wb-timeouts 1 .*eth fault: TX descriptor past the DDR aperture queued.*STAT 0x00000011 \\|.*errors: halted tx, last TX ERRINFO 0x00000013.*eth send: 0 x 100 bytes queued, 1 refused \\(ESTATE\\).*eth wait: 20 ms.*STAT 0x00000016 \\|.*errors: halted tx.*eth send: 0 x 100 bytes queued, 1 refused \\(ESTATE\\).*eth recover: OK in [0-9]+ us, TX state running.*eth send: 2 x 100 bytes queued, 0 refused.*eth wait: 40 ms.*driver: tx 3 rx 3 .*desc-errors tx 1 rx 0 .*halts tx 1 rx 0 soft-errors 0 recoveries 1 recover-timeouts 0 .*eth stop: OK.*poweroff: 0 failed.*DES0 write-backs held [1-9].*RESULT PASS")
    # F08 with ring wraps (decisions review): every DES0 write-back held 3 ms,
    # past the 2 ms deadline, through about 6 turns of the 16-descriptor ring
    # with the transmit ring full: 48 frames, then `eth load` (sequence and
    # payload checked) over at least 2 turns; nothing lost, no descriptor
    # error. All 48 back within `eth send`'s wait (2 ms per frame): the last
    # write-back, in slot 15 with the DMA's index wrapped to 0, is polled
    # after the deadline, not left to the 100 ms idle poll. Coalescing stays at the FX1 default (0); CNT/TIMER != 0 with
    # delayed write-backs is covered by fx1_eth_manager_wb-wrap.
    fx1_expect_test(freertos_cli_eth_wbwrap IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
        ARGS --eth-wb-delay-us 3000 --uart0-rx-file ${_rtos_dir}/tests/cli_eth_wbwrap.txt ${_eth_rx}
        REGEX "DES0 write-backs held 3000 us \\(fault injection\\).*eth send: 48 x 200 bytes queued, 0 refused, 48 received back.*driver: tx 48 rx 48 rx-trunc 0 desc-errors tx 0 rx 0 dropped 0 ring-full [1-9][0-9]*.*halts tx 0 rx 0 soft-errors 0 .*wb-timeouts [1-9][0-9]* .*eth load: sent ([3-9][0-9]|[1-9][0-9][0-9]), received [0-9]+, payload errors 0, refused 0.*eth load: PASS.*desc-errors tx 0 rx 0 dropped 0 .*halts tx 0 rx 0 .*eth stop: OK.*poweroff: 0 failed.*DES0 write-backs held [1-9][0-9]*.*RESULT PASS")
    # Ethernet review ER04: after `eth stats clear` the RX descriptor error of
    # an earlier fault stays cleared over further services and good traffic.
    fx1_expect_test(freertos_cli_eth_stats_clear IMAGE freertos_cli_ethfault RC 0 TIMEOUT_MS 3000
        ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_eth_stats_clear.txt ${_eth_rx}
        REGEX "eth fault: RX buffer past the DDR aperture.*eth recover: OK in [0-9]+ us, RX state running.*desc-errors tx 0 rx 1 .*halts tx 0 rx 1 soft-errors 0 recoveries 1 recover-timeouts 0 wb-inflight 0 wb-timeouts 0 .*eth stats: cleared.*desc-errors tx 0 rx 0 .*eth wait: 20 ms.*desc-errors tx 0 rx 0 .*halts tx 0 rx 0 .*eth send: 2 x 100 bytes queued, 0 refused, 2 received back.*driver: tx 2 rx 2 rx-trunc 0 desc-errors tx 0 rx 0 .*poweroff: 0 failed.*RESULT PASS")
    # Ethernet review gap 2 / N2: the FAULTED path on FX1. DES0 write-backs
    # held 100 ms keep the DMA from halting: `eth stop 0` times out, nothing is
    # accepted. `eth recover` while the old session's writes are in flight
    # fails and stays FAULTED (no reset, no ring rebuilt); once they landed it
    # succeeds, and no frame of the old session is delivered (rx 0 before new
    # traffic). Failed checks by design: stop, start, the first recover (3).
    fx1_expect_test(freertos_cli_eth_faulted IMAGE freertos_cli RC 1 TIMEOUT_MS 3000
        ARGS --eth-wb-delay-us 100000 --uart0-rx-file ${_rtos_dir}/tests/cli_eth_faulted.txt ${_eth_rx}
        REGEX "DES0 write-backs held 100000 us.*eth stop: ETIMEOUT in [0-9]+ us, state FAULTED.*eth: FAULTED.*eth send: 0 x 100 bytes queued, 1 refused \\(ESTATE\\).*eth start: ESTATE in [0-9]+ us, state FAULTED.*eth recover: ETIMEOUT in [0-9]+ us, from FAULTED, state FAULTED.*eth wait: 150 ms.*eth recover: OK in [0-9]+ us, from FAULTED, state running.*eth wait: 20 ms.*driver: tx 1 rx 0 .*recoveries 1 recover-timeouts 1 .*eth wait: 500 ms.*driver: tx 3 rx 2 .*failed 1.*eth stop: OK.*poweroff: 3 failed check\\(s\\).*RESULT FAIL code=0x403")
    # Ethernet gap G5: MDIO from a second task (`eth mdiopoll`) while the CLI
    # runs start, 20 cycles, a TX fault and recovery, the selftest (BMCR
    # writes), stop, an RX fault and recovery: every read returns the PHY ID,
    # some of them between stop and start and some with a direction halted.
    fx1_expect_test(freertos_cli_eth_mdio_lifecycle IMAGE freertos_cli_ethfault RC 0 TIMEOUT_MS 3000
        ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_eth_mdio_lifecycle.txt ${_eth_rx}
        REGEX "eth mdiopoll: started.*eth cycle: 20/20.*eth recover: OK in [0-9]+ us, TX state running.*eth selftest: PASS.*eth recover: OK in [0-9]+ us, RX state running.*eth send: 5 x 200 bytes queued, 0 refused, 5 received back.*eth mdiopoll: [1-9][0-9]* reads, 0 wrong or failed; [1-9][0-9]* while not running, [1-9][0-9]* with a direction halted.*eth mdiopoll: PASS.*poweroff: 0 failed.*RESULT PASS")
    set_tests_properties(fx1_smoke_freertos_cli_eth_faulted fx1_smoke_freertos_cli_eth_mdio_lifecycle fx1_smoke_freertos_cli_eth_loopback fx1_smoke_freertos_cli_eth_partner
        fx1_smoke_freertos_cli_eth_none fx1_smoke_freertos_cli_eth_fault fx1_smoke_freertos_cli_eth_load
        fx1_smoke_freertos_cli_eth_wbdelay fx1_smoke_freertos_cli_eth_wbwrap fx1_smoke_freertos_cli_eth_stats_clear
        PROPERTIES TIMEOUT 120)
    fx1_expect_test(freertos_cli_eth_stress IMAGE freertos_cli RC 0 TIMEOUT_MS 10000 LABEL fx1_stress
        ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_eth_stress.txt ${_eth_rx}
        REGEX "eth cycle: 100/100.*eth cycle: PASS.*eth load: PASS.*eth cycle: 100/100.*eth cycle: PASS.*poweroff: 0 failed.*RESULT PASS")
    set_tests_properties(fx1_stress_freertos_cli_eth_stress PROPERTIES TIMEOUT 1800)

    # Bad md/mw input: out-of-range numbers, ranges that wrap past 4 GiB or a
    # region end, and register holes that fault on the bus must all be
    # reported by the CLI, which then keeps working (no trap, no halt).
    fx1_expect_test(freertos_cli_bad_input IMAGE freertos_cli RC 0 TIMEOUT_MS 1000
        ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_bad_input.txt --uart0-rx-delay-us 60000 ${_rtos_rx}
        REGEX "md 0xfffffffc 1[\r\n]+md: address range not mapped.*md 0xfffffff0 4[\r\n]+md: address range not mapped.*md 0x100000000 1[\r\n]+usage: md.*md 99999999999 1[\r\n]+usage: md.*0x100000000[\r\n]+usage: mw.*md 0x001ffffc 2[\r\n]+md: address range not mapped.*md: bus error at 0x02008000.*md: bus error at 0x0200fffc.*md: bus error at 0x0c3ffffc.*mw: bus error at 0x02008000.*0x80000000: 0x.*0x90000000 <- 0xa5a5a5a5, reads back 0xa5a5a5a5.*0x90000000: 0xa5a5a5a5.*MTIME_LO.*poweroff: 0 failed.*RESULT PASS")
    # The boot gate: a failing IP check must stop the boot before the scheduler.
    # NPU N3: the `npu` commands (freertos/cmd_npu.c) and the job launcher
    # (platforms/fx1_soc/demo/npu_run.py) on the fixtures of fx1_npu_jobs. The
    # window addresses of chain / long are fixed by npu_job_gen (fixture.json).
    set(_npu_rx --uart0-rx-delay-us 60000 ${_rtos_rx})
    if(TARGET cdc::components::fx1_npu)
        fx1_expect_test(freertos_cli_npu IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_npu.txt ${_npu_rx}
            REGEX "ok   NPU, checks 8.*npu: VP_ID 0x46584e50, ABI 0x00010000.*npu: features 0x[0-9a-f]+ GEMM-bank rich DFC ABORT.*npu: idle.*npu selftest: GEMM bank K=32, INT32 outputs differing from the oracle 0 of 1024.*npu selftest: rich chain R1..R5, window bytes differing 0 of 8192.*D2 RESIDUAL, window bytes differing 0 of 8192.*npu selftest: PASS.*npu run: no job image.*npu wait: no job has run.*npu reset: recovery OK, soft reset OK, open OK.*npu reset: PASS.*poweroff: 0 failed.*RESULT PASS")
        fx1_expect_test(freertos_cli_npu_absent IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --no-npu --uart0-rx-file ${_rtos_dir}/tests/cli_npu.txt ${_npu_rx}
            REGEX "--   NPU: absent \\(fx1_soc --no-npu, or not built\\), skipped.*npu: absent \\(fx1_soc --no-npu.*npu info: no NPU.*npu status: no NPU.*npu selftest: no NPU.*npu run: no NPU.*npu wait: no NPU.*npu reset: no NPU.*poweroff: 0 failed.*RESULT PASS")
        # The same job twice (buffers released and reused), status between.
        fx1_expect_test(freertos_cli_npu_job IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --load 0x80650000:${FX1_NPU_JOBS_DIR}/chain/job.bin --load 0x80900000:${FX1_NPU_JOBS_DIR}/chain/window.bin
                 --uart0-rx-file ${_rtos_dir}/tests/cli_npu_job.txt ${_npu_rx}
            REGEX "npu run: started.*npu run: chain: OK, 5/5 ops \\(rich 5, neo 0, GEMM bank 0\\), accepted \\+5 retired \\+5, outputs 4/4 match.*npu run: model exec cycles [1-9][0-9]*, MAC ops 360448.*npu run: PASS.*npu run: started.*npu run: chain: OK, 5/5 ops.*outputs 4/4 match.*npu run: PASS.*npu: idle.*ACCEPTED 0x0000000a RETIRED 0x0000000a.*npu: last job chain: OK.*poweroff: 0 failed.*RESULT PASS")
        # A job stopped by `npu reset` while it runs, a short `npu wait` that
        # returns while it runs (the console answers), then the job again.
        fx1_expect_test(freertos_cli_npu_reset IMAGE freertos_cli RC 0 TIMEOUT_MS 5000
            ARGS --load 0x80650000:${FX1_NPU_JOBS_DIR}/long/job.bin --load 0x80A00000:${FX1_NPU_JOBS_DIR}/long/window.bin
                 --uart0-rx-file ${_rtos_dir}/tests/cli_npu_reset.txt ${_npu_rx}
            REGEX "npu run: started.*npu: running, job long op [0-9]+/8, [0-9] ms.*npu wait: still running after 1 ms.*npu reset: job long stopped: ABORTED at op [0-7].*npu reset: recovery OK, soft reset OK, open OK.*npu reset: PASS.*npu: idle.*npu: last job long: ABORTED.*npu run: started.*npu run: long: OK, 8/8 ops.*outputs 1/1 match.*npu run: PASS.*poweroff: 0 failed.*RESULT PASS")
        set_tests_properties(fx1_smoke_freertos_cli_npu_reset PROPERTIES TIMEOUT 300)
        # Review N4 (priority 2): `npu reset` while the NPU executes (after
        # `npu wait start`, ACCEPTED 1..7: operations accepted, not all
        # retired), under Ethernet load; the job stopped at an op after the
        # first, recovered, then the job again passes against its golden.
        fx1_expect_test(freertos_cli_npu_reset_exec IMAGE freertos_cli RC 0 TIMEOUT_MS 8000
            ARGS --load 0x80650000:${FX1_NPU_JOBS_DIR}/busy/job.bin --load 0x8E400000:${FX1_NPU_JOBS_DIR}/busy/window.bin
                 --uart0-rx-file ${_rtos_dir}/tests/cli_npu_reset_exec.txt ${_npu_rx}
            REGEX "eth load: started.*npu run: started.*npu wait start: first operation issued \\(op 0\\).*npu: running, job busy op [0-7]/8.*ACCEPTED 0x0000000[1-7] .*npu reset: job busy stopped: ABORTED at op [0-7].*npu reset: recovery OK, soft reset OK, open OK.*npu reset: PASS.*npu: last job busy: ABORTED.*npu run: started.*npu run: busy: OK, 8/8 ops.*outputs 1/1 match.*npu run: PASS.*eth load: sent [1-9][0-9]*, received [1-9][0-9]*, payload errors 0.*eth load: PASS.*poweroff: 0 failed.*RESULT PASS")
        set_tests_properties(fx1_smoke_freertos_cli_npu_reset_exec PROPERTIES TIMEOUT 600)
        # N4 coexistence: the `busy` fixture (long NPU work, large arena) with
        # Ethernet background traffic; ISP (legacy, profile) and SYS_DMA run
        # right after the NPU's first operation was issued (`npu wait start`):
        # ACCEPTED goes from 1..7 before the ISP fixture to 8 after it, so the
        # NPU's operations ran while the ISP ran. Every IP
        # against its own golden; UART, tick and console alive throughout.
        fx1_expect_test(freertos_cli_npu_coex IMAGE freertos_cli RC 0 TIMEOUT_MS 8000
            ARGS --load 0x80650000:${FX1_NPU_JOBS_DIR}/busy/job.bin --load 0x8E400000:${FX1_NPU_JOBS_DIR}/busy/window.bin
                 --uart0-rx-file ${_rtos_dir}/tests/cli_npu_coex.txt ${_npu_rx}
            REGEX "eth load: started.*npu run: started.*npu wait start: first operation issued \\(op 0\\).*ACCEPTED 0x0000000[1-7] .*isp 8-frame fixture: PASS.*ACCEPTED 0x00000008 .*dma copy: PASS.*isp 8-frame fixture \\(profile mode\\): PASS.*npu run: busy: OK, 8/8 ops \\(rich 8, neo 0, GEMM bank 0\\), accepted \\+8 retired \\+8, outputs 1/1 match.*npu run: PASS.*eth load: sent [1-9][0-9]*, received [1-9][0-9]*, payload errors 0.*eth load: PASS.*uptime [0-9]+ ms.*poweroff: 0 failed.*RESULT PASS")
        set_tests_properties(fx1_smoke_freertos_cli_npu_coex PROPERTIES TIMEOUT 600)
        # Review N4 R2: the same job twice with the console input queued: the
        # second `npu wait start` waits for the second job's own first push
        # (ACCEPTED beyond the first job's 5; at priority 2 the job may have
        # gone on to a later op by then), never the first job's state.
        fx1_expect_test(freertos_cli_npu_repeat IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --load 0x80650000:${FX1_NPU_JOBS_DIR}/chain/job.bin --load 0x80900000:${FX1_NPU_JOBS_DIR}/chain/window.bin
                 --uart0-rx-file ${_rtos_dir}/tests/cli_npu_repeat.txt ${_npu_rx}
            REGEX "npu run: chain: OK, 5/5 ops.*npu run: PASS.*npu run: started.*npu wait start: first operation issued \\(op [0-4]\\) after [0-9]+ ms.*ACCEPTED 0x0000000[6-9a].*npu run: chain: OK, 5/5 ops.*accepted \\+5 retired \\+5.*npu run: PASS.*poweroff: 0 failed.*RESULT PASS")
        if(FX1_PYTHON3)
            foreach(_job ${_npu_jobs})
                add_test(NAME fx1_regression_npu_run_${_job}
                         COMMAND ${FX1_PYTHON3} -B ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/npu_run.py
                                 --fx1-soc $<TARGET_FILE:fx1_soc> --elf ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli.elf
                                 --out ${CMAKE_CURRENT_BINARY_DIR}/npu_run/${_job} ${FX1_NPU_JOBS_DIR}/${_job})
                set_tests_properties(fx1_regression_npu_run_${_job} PROPERTIES TIMEOUT 600 LABELS "fx1;fx1_regression;npu")
            endforeach()
            # Review N3 R1/R3: output-directory safety, clean environment.
            add_test(NAME fx1_regression_npu_run_launcher
                     COMMAND ${FX1_PYTHON3} -B ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/tests/test_npu_run_launcher.py
                             ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/npu_run.py $<TARGET_FILE:fx1_soc>
                             ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli.elf ${FX1_NPU_JOBS_DIR}/chain
                             ${CMAKE_CURRENT_BINARY_DIR}/npu_run_launcher_test)
            set_tests_properties(fx1_regression_npu_run_launcher PROPERTIES TIMEOUT 600 LABELS "fx1;fx1_regression;npu")
        endif()
    else()
        fx1_expect_test(freertos_cli_npu_absent IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_npu.txt ${_npu_rx}
            REGEX "--   NPU: absent \\(fx1_soc --no-npu, or not built\\), skipped.*npu: absent.*npu info: no NPU.*npu run: no NPU.*npu reset: no NPU.*poweroff: 0 failed.*RESULT PASS")
    endif()
    fx1_expect_test(freertos_cli_hwcheck_fail IMAGE freertos_cli_hwfail RC 1 TIMEOUT_MS 300
        REGEX "FAIL ISP.*boot halted: hwcheck FAIL.*RESULT FAIL code=0x50")
    # CSI-2 M6b: the `camera` commands. With --camera: nominal session (probe,
    # 64x32 RAW12 4 lanes and RAW10 2 lanes against the golden, ISP ownership
    # with `isp selftest`, status, stop) and fault session (I2C host disabled ->
    # stop ESENSOR / state 3, start refused, I2C back -> stop OK, recover,
    # frames from 1 again); without --camera: absent everywhere, nothing
    # counted as failed. The TPG session (640x480 against its golden, 4K
    # metadata and RAW spot check) is a regression test.
    if(TARGET cdc::components::fx1_csi2_controller)
        set(_cam_rx --uart0-rx-delay-us 60000 ${_rtos_rx})
        # `csi ok N` counts the captures the manager took in by the status: the
        # sensor keeps streaming after `camera capture 4`, and how many more
        # arrive before the status depends on the CLI image's speed (code
        # layout: the D3 direct backend made the capture loop slower, 4 -> 7).
        fx1_expect_test(freertos_cli_camera IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera.txt ${_cam_rx}
            REGEX "ok   CSI-2 RX, checks [0-9]+.*ok   I2C0 \\+ sensor, checks [0-9]+.*total: [0-9]+ checks, 0 failures -> PASS.*sensor model_id 0x0000f1c5.*camera probe: PASS.*camera start: PASS.*isp selftest: the ISP is in use by the camera.*capture 1 FRAME_ID 1 side 0 isp seq 0 zero-copy out 0 64x32 raw frame 1 raw ok crc 0x[0-9a-f]+ = golden frame 1.*capture 4 FRAME_ID 4 side 1 isp seq 3 zero-copy out 3 64x32 raw frame 4 raw ok crc 0x[0-9a-f]+ = golden frame 4.*4/4 frames, drops 0.*camera capture: PASS.*csi ok [4-9] err 0.*camera stop: OK.*64x32 RAW10, 2 lane.*staged out 0 64x32 raw frame [0-9]+ raw ok crc 0x[0-9a-f]+ = golden frame.*2/2 frames, drops 0.*camera capture: PASS.*camera stop: OK.*isp 8-frame fixture: PASS.*poweroff: 0 failed.*RESULT PASS")
        # Ethernet gap G6: the camera (two sessions, frames against the golden)
        # while `eth load` runs background traffic with a payload check. Found
        # the I2C false timeout after a preemption (drivers/fx1_i2c.c finish).
        # 90..340 s host: label fx1_stress (not required; the gate's 120 s).
        # Under the load the receiver may drop sensor frames, and which ones
        # depends on code layout (ISP stream S2 review: a never-run 0x800-byte
        # padding of the baseline drops frame 4): the host check requires every
        # frame of both sessions (4/4, 2/2) RAW ok, FRAME_ID = RAW frame = golden
        # frame with the golden header's CRC, strictly increasing, no start
        # failure (EDEV fails), not a fixed frame number.
        find_program(FX1_PYTHON3 python3)
        set(_eth_cam_check)
        if(FX1_PYTHON3)
            set(_eth_cam_check CHECK ${FX1_PYTHON3} ${_rtos_dir}/tests/check_cli_eth_camera.py
                --golden ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_isp/camera_isp_golden.h)
            add_test(NAME fx1_unit_check_cli_eth_camera
                     COMMAND ${FX1_PYTHON3} ${_rtos_dir}/tests/check_cli_eth_camera.py
                             --golden ${CMAKE_CURRENT_SOURCE_DIR}/tests/camera_isp/camera_isp_golden.h --selftest)
            set_tests_properties(fx1_unit_check_cli_eth_camera PROPERTIES TIMEOUT 60 LABELS "fx1;fx1_unit")
        endif()
        fx1_expect_test(freertos_cli_eth_camera IMAGE freertos_cli RC 0 TIMEOUT_MS 3000 LABEL fx1_stress
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_eth_camera.txt ${_cam_rx}
            REGEX "eth load: started.*camera start: PASS.*camera capture: 4/4 frames.*camera capture: PASS.*camera start: PASS.*camera capture: 2/2 frames.*camera capture: PASS.*eth load: sent [1-9][0-9]*, received [1-9][0-9]*, payload errors 0.*eth load: PASS.*eth cycle: 5/5.*poweroff: 0 failed.*RESULT PASS"
            ${_eth_cam_check})
        set_tests_properties(fx1_stress_freertos_cli_eth_camera PROPERTIES TIMEOUT 1800)
        fx1_expect_test(freertos_cli_camera_fault IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_fault.txt ${_cam_rx}
            REGEX "camera capture: PASS.*0x10030010 <- 0x00000000.*camera stop: ESENSOR in [0-9]+ us, state stopped, sensor not confirmed.*camera: stopped, sensor not confirmed, last stop ESENSOR.*sensor errors 1.*camera start: camera is stopped, sensor not confirmed \\(camera stop first\\).*0x10030010 <- 0x00000001.*camera stop: OK in [0-9]+ us, state idle.*camera recover: OK, state running.*camera recover: PASS.*raw frame 1 raw ok crc 0x[0-9a-f]+ = golden frame 1.*raw frame 2 raw ok crc 0x[0-9a-f]+ = golden frame 2.*camera capture: PASS.*camera stop: OK.*poweroff: 0 failed.*RESULT PASS")
        fx1_expect_test(freertos_cli_camera_absent IMAGE freertos_cli RC 0 TIMEOUT_MS 3000
            ARGS --uart0-rx-file ${_rtos_dir}/tests/cli_camera_absent.txt ${_cam_rx}
            REGEX "--   CSI-2 RX: absent \\(fx1_soc without --camera\\), skipped.*ok   I2C0, checks [0-9]+.*total: [0-9]+ checks, 0 failures -> PASS.*camera: absent.*camera start: camera probe first.*camera stop: not running.*camera capture: not running.*camera: idle.*camera mode: W 8..3840.*isp 8-frame fixture: PASS.*poweroff: 0 failed.*RESULT PASS")
        # Direct CSI-2 -> ISP (plan DIRECT_CSI_ISP D3.2): `camera path direct`,
        # RAW12 / RAW10 sensor frames against the golden (no RAW in memory: raw
        # n/a), path refused while running, the ISP owned by the camera, status
        # with the context outcomes, back to memory (zero-copy frames), TPG 640
        # direct; nothing failed.
        fx1_expect_test(freertos_cli_camera_direct IMAGE freertos_cli RC 0 TIMEOUT_MS 5000 LABEL fx1_regression
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_direct.txt ${_cam_rx}
            REGEX "camera probe: PASS.*64x32 RAW12, 4 lane\\(s\\), source sensor, golden yes, path direct.*camera start: PASS.*camera path: camera is running \\(camera stop first\\).*isp selftest: the ISP is in use by the camera.*capture [0-9]+ FRAME_ID [0-9]+ epoch [0-9]+ isp frame [1-9][0-9]* direct out [0-3] 64x32 raw n/a crc 0x[0-9a-f]+ = golden frame [0-9]+.*4/4 frames, drops 0.*camera capture: PASS.*direct ok [4-9][0-9]*, reset 0, csi_dropped 0, csi_missing_fe 0, invalid 0, isp_failed 0.*camera stop: OK.*64x32 RAW10, 2 lane\\(s\\), source sensor, golden yes, path direct.*direct out [0-3] 64x32 raw n/a crc 0x[0-9a-f]+ = golden frame.*2/2 frames.*camera capture: PASS.*camera stop: OK.*path memory.*zero-copy out [0-3] 64x32 raw frame [0-9]+ raw ok crc 0x[0-9a-f]+ = golden frame.*2/2 frames.*camera capture: PASS.*camera stop: OK.*poweroff: 0 failed.*RESULT PASS")
        set_tests_properties(fx1_regression_freertos_cli_camera_direct PROPERTIES TIMEOUT 1800)
        # Bandwidth measurement BW1 (plan CSI_ISP_BW): the same short direct
        # session (RAW12 4 lanes, then RAW10 2 lanes) with --bw-report and the
        # NV12 dump, checked by check_bw_report.py (completeness, DMA pairing,
        # no RAW in DDR, per-capture volumes from the geometry, output times
        # against the DMA log, dumps = the firmware's CRC), and without any
        # observer: UART log and verdict time must be identical (on / off).
        if(FX1_PYTHON3)
            set(_bw_out ${CMAKE_CURRENT_BINARY_DIR}/bw_direct)
            set(_bw_chk ${FX1_PYTHON3} ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/tools/check_bw_report.py)
            add_test(NAME fx1_regression_freertos_cli_camera_direct_bw_clean
                     COMMAND ${CMAKE_COMMAND} -E rm -rf ${_bw_out}/nv12 ${_bw_out}/bw.jsonl)
            set_tests_properties(fx1_regression_freertos_cli_camera_direct_bw_clean PROPERTIES
                FIXTURES_SETUP fx1_bw_direct_clean LABELS "fx1;fx1_regression")
            fx1_expect_test(freertos_cli_camera_direct_bw IMAGE freertos_cli RC 0 TIMEOUT_MS 5000 LABEL fx1_regression
                ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_direct_bw.txt ${_cam_rx}
                     --bw-report ${_bw_out}/bw.jsonl --bw-dump-nv12 ${_bw_out}/nv12
                REGEX "64x32 RAW12, 4 lane\\(s\\), source sensor, golden yes, path direct.*2/2 frames, drops 0.*camera capture: PASS.*64x32 RAW10, 2 lane\\(s\\), source sensor, golden yes, path direct.*2/2 frames, drops 0.*camera capture: PASS.*poweroff: 0 failed.*bw report: .*RESULT PASS"
                CHECK ${_bw_chk} check ${_bw_out}/bw.jsonl --dump-dir ${_bw_out}/nv12
                      --uart-log ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli_camera_direct_bw.uart.log --direct-only --min-good 4)
            set_tests_properties(fx1_regression_freertos_cli_camera_direct_bw PROPERTIES TIMEOUT 1800
                FIXTURES_REQUIRED fx1_bw_direct_clean FIXTURES_SETUP fx1_bw_direct_runs)
            fx1_expect_test(freertos_cli_camera_direct_bw_off IMAGE freertos_cli RC 0 TIMEOUT_MS 5000 LABEL fx1_regression
                ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_direct_bw.txt ${_cam_rx}
                REGEX "camera capture: PASS.*camera capture: PASS.*poweroff: 0 failed.*RESULT PASS"
                CHECK ${CMAKE_COMMAND} -E true)
            set_tests_properties(fx1_regression_freertos_cli_camera_direct_bw_off PROPERTIES TIMEOUT 1800
                FIXTURES_SETUP fx1_bw_direct_runs)
            add_test(NAME fx1_regression_freertos_cli_camera_direct_bw_same_run
                     COMMAND ${_bw_chk} same-run
                             ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli_camera_direct_bw.uart.log
                             ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli_camera_direct_bw_off.uart.log
                             ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli_camera_direct_bw.uart.log.console
                             ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli_camera_direct_bw_off.uart.log.console)
            set_tests_properties(fx1_regression_freertos_cli_camera_direct_bw_same_run PROPERTIES TIMEOUT 60
                FIXTURES_REQUIRED fx1_bw_direct_runs LABELS "fx1;fx1_regression"
                PASS_REGULAR_EXPRESSION "same-run PASS")
            # Review BW1 F3: the checker must reject wrong DMA bytes / status, a
            # write past its plane, short AXIS bytes, a changed NV12 byte, a
            # missing response or footer, on copies of the report above.
            add_test(NAME fx1_regression_freertos_cli_camera_direct_bw_checker_selftest
                     COMMAND ${_bw_chk} selftest ${_bw_out}/bw.jsonl --dump-dir ${_bw_out}/nv12
                             --uart-log ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli_camera_direct_bw.uart.log
                             --direct-only --min-good 4)
            set_tests_properties(fx1_regression_freertos_cli_camera_direct_bw_checker_selftest PROPERTIES TIMEOUT 120
                FIXTURES_REQUIRED fx1_bw_direct_runs LABELS "fx1;fx1_regression"
                PASS_REGULAR_EXPRESSION "selftest PASS")
            # Review BW1 F2: the counters are the ISP DMA masters' first hop. An
            # injected ODMA write error is in the report as an issued write with an
            # error response, at the shim's address and issue time, and the shim saw
            # exactly the report's writes; an IDMA read held 100 us keeps its issue time.
            fx1_expect_test(camera_mgr_direct_odma_err_bw IMAGE camera_mgr_direct_odma_err RC 0 TIMEOUT_MS 200
                LABEL fx1_regression REGEX "RESULT PASS"
                ARGS --camera --isp-dma-fault odma-error:106 --bw-report ${_bw_out}/odma_err.jsonl
                CHECK ${_bw_chk} check ${_bw_out}/odma_err.jsonl --expect-dma-errors ISP_ODMA:1 --direct-only --min-good 4)
            set_tests_properties(fx1_regression_camera_mgr_direct_odma_err_bw PROPERTIES TIMEOUT 1800)
            fx1_expect_test(camera_isp_idma_stall_bw IMAGE camera_isp_raw12 RC 0 TIMEOUT_MS 80
                LABEL fx1_regression REGEX "idma-stall:10:100, [0-9]+ IDMA read\\(s\\) seen, fired at #10.*RESULT PASS"
                ARGS --camera --isp-dma-fault idma-stall:10:100 --bw-report ${_bw_out}/idma_stall.jsonl
                CHECK ${_bw_chk} check ${_bw_out}/idma_stall.jsonl --expect-stall ISP_IDMA:10:100 --min-good 0)
            set_tests_properties(fx1_regression_camera_isp_idma_stall_bw PROPERTIES TIMEOUT 1800)
        endif()
        fx1_expect_test(freertos_cli_camera_direct_tpg IMAGE freertos_cli RC 0 TIMEOUT_MS 5000 LABEL fx1_regression
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_direct_tpg.txt ${_cam_rx}
            REGEX "camera probe: PASS.*640x480 RAW12, source tpg, golden yes, path direct.*camera start: PASS.*direct out [0-3] 640x480 raw n/a crc 0x[0-9a-f]+ = golden.*direct out [0-3] 640x480 raw n/a crc 0x[0-9a-f]+ = golden.*2/2 frames, drops 0.*camera capture: PASS.*direct ok [2-9], reset 0, csi_dropped 0, csi_missing_fe 0, invalid 0, isp_failed 0.*camera stop: OK.*poweroff: 0 failed.*RESULT PASS")
        set_tests_properties(fx1_regression_freertos_cli_camera_direct_tpg PROPERTIES TIMEOUT 1800)
        fx1_expect_test(freertos_cli_camera_tpg IMAGE freertos_cli RC 0 TIMEOUT_MS 5000 LABEL fx1_regression
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_tpg.txt ${_cam_rx}
            REGEX "camera probe: PASS.*640x480 RAW12, source tpg, golden yes.*640x480 raw ok crc 0x[0-9a-f]+ = golden.*640x480 raw ok crc 0x[0-9a-f]+ = golden.*2/2 frames, drops 0.*3840x2160 raw ok crc skipped \\(size\\): full golden not compared, Y spot ok UV spot ok \\(64 bytes\\).*1/1 frames, drops 0.*camera capture: PASS.*camera stop: OK.*poweroff: 0 failed.*RESULT PASS")
        # Negative: frames from a RAW file (64x32 RAW12, every sample 0x123)
        # instead of the pattern: the RAW spot check and the golden must both
        # fail, the capture is counted failed, poweroff ends with FAIL.
        fx1_expect_test(freertos_cli_camera_mismatch IMAGE freertos_cli RC 1 TIMEOUT_MS 3000 LABEL fx1_regression
            ARGS --camera --camera-raw ${_rtos_dir}/tests/cli_camera_mismatch.raw
                 --uart0-rx-file ${_rtos_dir}/tests/cli_camera_mismatch.txt ${_cam_rx}
            REGEX "camera probe: PASS.*camera start: PASS.*64x32 raw frame [0-9]+ raw BAD crc 0x[0-9a-f]+ GOLDEN MISMATCH.*64x32 raw frame [0-9]+ raw BAD crc 0x[0-9a-f]+ GOLDEN MISMATCH.*camera capture: 2/2 frames.*camera capture: FAIL.*camera stop: OK.*poweroff: 1 failed.*RESULT FAIL")
        set_tests_properties(fx1_regression_freertos_cli_camera_mismatch PROPERTIES TIMEOUT 1800)
        # M6b review F1: `camera start` fails after configure (I2C host lost
        # before stream-on, test image): the CLI cleans up (stop ESENSOR, state
        # 3, ISP released), I2C back -> stop OK, `isp selftest` PASS, start and
        # capture again against the golden. The failed start is counted.
        fx1_expect_test(freertos_cli_camera_startfault IMAGE freertos_cli_camfault RC 1 TIMEOUT_MS 3000 LABEL fx1_regression
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_startfault.txt ${_cam_rx}
            REGEX "camera probe: PASS.*test fault: I2C host disabled before stream-on.*camera start: cleanup stop ESENSOR, state stopped, sensor not confirmed.*camera start: EDEV.*camera start: FAIL.*camera: stopped, sensor not confirmed, last start EDEV.*isp 8-frame fixture: PASS.*0x10030010 <- 0x00000001.*camera stop: OK in [0-9]+ us, state idle.*isp 8-frame fixture: PASS.*camera start: OK.*= golden frame 1.*= golden frame 2.*camera capture: PASS.*camera stop: OK.*poweroff: 1 failed.*RESULT FAIL")
        # M6b review F2: TPG 4K with the CRC skipped: a good frame (spot ok),
        # then ODMA Y of slot 0 moved to scratch DDR (Y not written: Y spot
        # BAD, UV ok), then UV moved (UV spot BAD, Y ok); the poisoned sample
        # positions keep the first frame's data from passing.
        fx1_expect_test(freertos_cli_camera_nv12_fault IMAGE freertos_cli RC 1 TIMEOUT_MS 5000 LABEL fx1_regression
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_nv12_fault.txt ${_cam_rx}
            REGEX "3840x2160 raw ok crc skipped \\(size\\): full golden not compared, Y spot ok UV spot ok.*camera capture: PASS.*0x110030a0 <- 0x8f000000.*3840x2160 raw ok crc skipped \\(size\\): full golden not compared, Y spot BAD UV spot ok.*camera capture: FAIL.*0x110030a8 <- 0x8f800000.*3840x2160 raw ok crc skipped \\(size\\): full golden not compared, Y spot ok UV spot BAD.*camera capture: FAIL.*poweroff: 2 failed.*RESULT FAIL")
        # M6b re-review F2: CRC captures, then spot-checked ones on the same
        # ring (test image: the 4K CRC is the golden's): slot 0 went through
        # the CRC path and must come back poisoned, so a redirected UV, then
        # Y, of slot 0 is caught after the ring has wrapped.
        fx1_expect_test(freertos_cli_camera_mixed_crc IMAGE freertos_cli_camfault RC 1 TIMEOUT_MS 5000 LABEL fx1_regression
            ARGS --camera --uart0-rx-file ${_rtos_dir}/tests/cli_camera_mixed_crc.txt ${_cam_rx}
            REGEX "capture 1 FRAME_ID 1 side 0 isp seq 0 zero-copy out 0 3840x2160 raw ok crc 0x1420e85c = golden.*3/3 frames.*camera capture: PASS.*0x110030a8 <- 0x8f800000.*out 0 3840x2160 raw ok crc skipped \\(size\\): full golden not compared, Y spot ok UV spot BAD.*camera capture: FAIL.*camera stop: OK.*crc 0x1420e85c = golden.*3/3 frames.*0x110030a0 <- 0x8f000000.*out 0 3840x2160 raw ok crc skipped \\(size\\): full golden not compared, Y spot BAD UV spot ok.*camera capture: FAIL.*poweroff: 2 failed.*RESULT FAIL")
        set_tests_properties(fx1_regression_freertos_cli_camera_startfault fx1_regression_freertos_cli_camera_nv12_fault
            fx1_regression_freertos_cli_camera_mixed_crc PROPERTIES TIMEOUT 1800)
        foreach(_t freertos_cli_camera freertos_cli_camera_fault freertos_cli_camera_absent)
            set_tests_properties(fx1_smoke_${_t} PROPERTIES TIMEOUT 1800)
        endforeach()
        set_tests_properties(fx1_regression_freertos_cli_camera_tpg PROPERTIES TIMEOUT 1800)
    endif()
    # The handoff example (docs/FW_GETTING_STARTED.md): kept building and passing.
    fx1_smoke_test(example_quickstart TIMEOUT_MS 200
        SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/examples/quickstart/main.c)
    # Plan C12: hart 0 streams the ISP while hart 1 runs SYS_DMA copies in its
    # own DDR region; both data paths are checked.
    fx1_smoke_test(shared_mem_concurrent TIMEOUT_MS 1000
        SOURCE ${_isp_dir}/main.c
        EXTRA_SOURCES ${_isp_sources} ${CMAKE_CURRENT_SOURCE_DIR}/tests/shared_mem/hart1_dma.c
                      ${_at_dir}/atomic_common.c
        DEFINES ISP_FX_PROFILE=0 ISP_FX_BACKLOG=0 ISP_FX_HART1_DMA=1
        INCLUDES ${_isp_includes} ${_at_dir} DEPENDS ${_isp_depends} ${_at_dir}/atomic_common.h)
    # Negative control: under the upstream VP++ lock model SYS_DMA does not
    # take part, so a DMA write is lost inside an AMO. (No such control for
    # lrsc_masters: upstream drops an LR reservation after 17 instructions, so
    # its SCs fail there for an unrelated reason; mutations cover it instead.)
    fx1_expect_test(amo_dma_no_monitor IMAGE amo_dma RC 1 TIMEOUT_MS 200
        ARGS --no-exclusive-monitor REGEX "RESULT FAIL code=0x20")
    # The committed ISP fixture must still match the pinned Python reference.
    # Needs python3 + numpy, so it is a regression check and only registered
    # when they are available (the smoke tests never need Python).
    # The `python3` on PATH (the one the ISP tools use), not FindPython3's
    # newest interpreter, which may lack numpy.
    find_program(FX1_PYTHON3 python3)
    if(FX1_PYTHON3)
        execute_process(COMMAND ${FX1_PYTHON3} -c "import numpy"
                        RESULT_VARIABLE _fx1_numpy OUTPUT_QUIET ERROR_QUIET)
        if(_fx1_numpy EQUAL 0)
            add_test(NAME fx1_regression_isp_fixture_check
                     COMMAND ${FX1_PYTHON3} ${_isp_dir}/gen_fixture.py --check)
            set_tests_properties(fx1_regression_isp_fixture_check PROPERTIES
                TIMEOUT 120 LABELS "fx1;fx1_regression")
            # CSI-2 M6a: the camera -> ISP golden header is up to date, and the
            # artifacts of a RAW12 / RAW10 run check out on the host.
            if(TARGET cdc::components::fx1_csi2_controller AND TARGET fx1_isp_run_raw)
                add_test(NAME fx1_regression_camera_isp_golden_check
                         COMMAND ${FX1_PYTHON3} ${_cisp}/gen_golden.py --check
                                 --run-raw $<TARGET_FILE:fx1_isp_run_raw>)
                set_tests_properties(fx1_regression_camera_isp_golden_check PROPERTIES
                    TIMEOUT 600 LABELS "fx1;fx1_regression")
                foreach(_bits 12 10)
                    add_test(NAME fx1_regression_camera_isp_artifacts_raw${_bits}
                             COMMAND ${FX1_PYTHON3} ${_cisp}/check_artifacts.py --bits ${_bits}
                                     --sim $<TARGET_FILE:fx1_soc>
                                     --elf ${CMAKE_CURRENT_BINARY_DIR}/camera_isp_art_raw${_bits}.elf
                                     --run-raw $<TARGET_FILE:fx1_isp_run_raw>
                                     --out ${CMAKE_CURRENT_BINARY_DIR}/camera_isp_art_raw${_bits})
                    set_tests_properties(fx1_regression_camera_isp_artifacts_raw${_bits} PROPERTIES
                        TIMEOUT 1800 LABELS "fx1;fx1_regression")
                endforeach()
                # Large frames: 3840x2160 RAW12 from the CSI-2 RX TPG (stdlib only).
                add_test(NAME fx1_regression_camera_isp_tpg4k
                         COMMAND ${FX1_PYTHON3} ${_cisp}/check_tpg4k.py --sim $<TARGET_FILE:fx1_soc>
                                 --elf ${CMAKE_CURRENT_BINARY_DIR}/camera_isp_tpg4k.elf
                                 --out ${CMAKE_CURRENT_BINARY_DIR}/camera_isp_tpg4k)
                set_tests_properties(fx1_regression_camera_isp_tpg4k PROPERTIES
                    TIMEOUT 3600 LABELS "fx1;fx1_regression")
                # The same frames on the direct path (D3.3): NV12 = golden, direct-only traffic.
                add_test(NAME fx1_regression_camera_direct_tpg4k
                         COMMAND ${FX1_PYTHON3} ${_cisp}/check_tpg4k.py --sim $<TARGET_FILE:fx1_soc>
                                 --elf ${CMAKE_CURRENT_BINARY_DIR}/camera_direct_tpg4k.elf
                                 --out ${CMAKE_CURRENT_BINARY_DIR}/camera_direct_tpg4k --direct
                                 --raw-pattern ${_raw_pattern})
                set_tests_properties(fx1_regression_camera_direct_tpg4k PROPERTIES
                    TIMEOUT 3600 LABELS "fx1;fx1_regression")
            endif()
        endif()
        # The ISP demo's pack step (isp_pack.py, stdlib only) on synthetic
        # dumps: damaged results, dumps, jobs and a failing preview must all
        # be rejected (review G6a R2).
        # The `isp run auto` policy and probe grid (fw/fx1_soc/freertos/isp_auto_policy.h) on the host,
        # as the SDK Makefile builds it (review Stop B R1: probe grid per Bayer phase).
        add_executable(fx1_isp_auto_policy_test ${CMAKE_CURRENT_SOURCE_DIR}/freertos/tests/isp_auto_policy_test.c)
        target_include_directories(fx1_isp_auto_policy_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/freertos)
        # -UNDEBUG: the test is assert-based (the SDK Makefile builds it without NDEBUG).
        target_compile_options(fx1_isp_auto_policy_test PRIVATE -std=c99 -Wall -Wextra -Werror -UNDEBUG)
        add_test(NAME fx1_regression_isp_auto_policy COMMAND fx1_isp_auto_policy_test)
        set_tests_properties(fx1_regression_isp_auto_policy PROPERTIES TIMEOUT 60 LABELS "fx1;fx1_regression")
        add_test(NAME fx1_regression_isp_demo_pack
                 COMMAND ${FX1_PYTHON3} ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/tests/test_pack.py)
        set_tests_properties(fx1_regression_isp_demo_pack PROPERTIES
            TIMEOUT 120 LABELS "fx1;fx1_regression")
        # ISP stream (isp-stream) S1: the session ABI of fx1/fx1_isp_stream.h against its Python
        # mirror, the DDR layout, RAW conversion, manifest/profile checks and refusals
        # (isp_stream_prep.py, stdlib only), and the stand-alone reference of a fixture sequence.
        set(_fx1_stream_ref)
        if(TARGET fx1_isp_run_raw)
            set(_fx1_stream_ref --run-raw $<TARGET_FILE:fx1_isp_run_raw>)
        endif()
        add_test(NAME fx1_regression_isp_stream_prep
                 COMMAND ${FX1_PYTHON3} ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/tests/test_stream_prep.py
                         --cc ${CMAKE_C_COMPILER} ${_fx1_stream_ref})
        set_tests_properties(fx1_regression_isp_stream_prep PROPERTIES
            TIMEOUT 300 LABELS "fx1;fx1_regression")
        # ISP stream S2: FreeRTOS `isp stream`, the sim-control doorbell and the fx1_soc
        # --isp-stream-spool host bridge. Every captured frame against the stand-alone model
        # (queue 1/2/4, each Bayer phase at its smallest geometry, legacy mode, a slow host),
        # the stop paths (LIMIT, `isp stream stop`, SIGINT, SIGINT while a held host drains), the
        # spool budget (firmware admission at its boundaries, the bridge's byte guard), negative
        # probes (no bridge, a session not attached, bad descriptor, a session run twice, a stale
        # record, a foreign ACK, a spool write failure, ISP owned)
        # and D65 -> A -> D65 x 2 at 2688x1520 against the shipped golden.
        if(TARGET fx1_isp_run_raw)
            add_test(NAME fx1_regression_isp_stream_platform
                     COMMAND ${FX1_PYTHON3} ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/tests/test_stream_platform.py
                             --fx1-soc $<TARGET_FILE:fx1_soc> --elf ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli.elf
                             --run-raw $<TARGET_FILE:fx1_isp_run_raw> --real)
            set_tests_properties(fx1_regression_isp_stream_platform PROPERTIES
                TIMEOUT 900 LABELS "fx1;fx1_regression")
            # ISP stream S3: the launcher (isp_stream.py run / encode): video against the spool and
            # the spool against the model, the four colorimetries, Ctrl+C / limit / hard stop /
            # drain timeout, preflight, encoder failures and bad videos (fake ffmpeg), FW and
            # capture errors, re-encode. Needs the system ffmpeg/ffprobe with libx264 (not shipped):
            # without them the test is not registered and the gate reports it missing.
            find_program(FX1_FFMPEG ffmpeg)
            find_program(FX1_FFPROBE ffprobe)
            if(FX1_FFMPEG AND FX1_FFPROBE)
                add_test(NAME fx1_regression_isp_stream_launcher
                         COMMAND ${FX1_PYTHON3} ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/tests/test_stream_launcher.py
                                 --fx1-soc $<TARGET_FILE:fx1_soc> --elf ${CMAKE_CURRENT_BINARY_DIR}/freertos_cli.elf
                                 --run-raw $<TARGET_FILE:fx1_isp_run_raw> --real)
                set_tests_properties(fx1_regression_isp_stream_launcher PROPERTIES
                    TIMEOUT 900 LABELS "fx1;fx1_regression")
            endif()
        endif()
        # VP-only post-Demosaic capture (fx1_soc --dump-isp-demosaic): the ISP
        # demo on the repository's D65 frame, two frames; the final frame's
        # capture and NV12 must equal the stand-alone model's (exit 1 otherwise).
        add_test(NAME fx1_regression_isp_demosaic
                 COMMAND ${FX1_PYTHON3} ${CMAKE_SOURCE_DIR}/platforms/fx1_soc/demo/run_isp_demo.py
                         --raw ${CMAKE_SOURCE_DIR}/components/isp_tlm/input/D65_raw_2688x1520_5376.raw
                         --profile ${_isp}/samples/profiles/shared_bggr_2688x1520_full.csrw --frames 2
                         --build-dir ${CMAKE_BINARY_DIR} --out ${CMAKE_CURRENT_BINARY_DIR}/isp_demosaic --dump-demosaic)
        set_tests_properties(fx1_regression_isp_demosaic PROPERTIES
            TIMEOUT 600 LABELS "fx1;fx1_regression" FAIL_REGULAR_EXPRESSION "MISMATCH|FAILED")
    endif()
    # Throughput probe under both quanta (plan C11); slower, so fx1_regression.
    fx1_firmware(perf_loop SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/perf_loop/main.c)
    foreach(quantum 1000 10000)
        add_test(NAME fx1_regression_perf_loop_q${quantum}ns
                 COMMAND $<TARGET_FILE:fx1_soc> --fw ${CMAKE_CURRENT_BINARY_DIR}/perf_loop.elf
                         --timeout-ms 1000 --quantum-ns ${quantum} --quiet-uart)
        set_tests_properties(fx1_regression_perf_loop_q${quantum}ns PROPERTIES
            TIMEOUT 300 LABELS "fx1;fx1_regression"
            FAIL_REGULAR_EXPRESSION "\\[fx1_soc\\] (RESULT FAIL|RESULT TIMEOUT|ERROR)")
    endforeach()
    # A target that never answers must stop the run as an integration error,
    # not let the guest continue to PASS (review G2-R2).
    fx1_firmware(silent_read SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/silent_read/main.c)
    add_test(NAME fx1_smoke_silent_target
             COMMAND $<TARGET_FILE:test_fx1_cpu_silent_target> ${CMAKE_CURRENT_BINARY_DIR}/silent_read.elf)
    set_tests_properties(fx1_smoke_silent_target PROPERTIES TIMEOUT 120 LABELS "fx1;fx1_smoke")
    # A fault while holding the console lock must still give FAIL 0xE005.
    fx1_expect_test(trap_in_log RC 1 REGEX "RESULT FAIL code=0xe005")

    # ── DDR3 on the CPU (DDR3 VP subtask 5) ──
    set(_ddr3_dir ${CMAKE_CURRENT_SOURCE_DIR}/tests/ddr3)
    # Firmware-init boot from BootROM/SRAM: identity, commit reject, init, memory,
    # region decode miss -> fault + PLIC, power, two harts.
    fx1_rom_firmware(ddr3_fw_init SOURCES ${_ddr3_dir}/fw_init.c)
    foreach(quantum 1000 10000)
        fx1_expect_test(ddr3_fw_init_q${quantum}ns IMAGE ddr3_fw_init RC 0 TIMEOUT_MS 3000
            ARGS --ddr-boot firmware --quantum-ns ${quantum}
            REGEX "A: identity.*B: commit reject, recommit, ready.*C: word/half/byte.*D: region decode miss.*E: self-refresh.*F: two harts.*RESULT PASS")
    endforeach()
    # Errors and recovery with a host fault schedule (simulated time from CPU
    # release; the firmware gets the same schedule as defines).
    fx1_rom_firmware(ddr3_fault_recovery SOURCES ${_ddr3_dir}/fault_recovery.c
        DEFINES FAULT_CE_MS=1000 FAULT_UE_MS=1010 FAULT_TIMEOUT_MS=1020 FAULT_FATAL_MS=2000)
    fx1_expect_test(ddr3_fault_recovery IMAGE ddr3_fault_recovery RC 0 TIMEOUT_MS 4000
        ARGS --ddr-boot firmware --ddr3-fault 1000000:ce:0x80100000 --ddr3-fault 1010000:ue:0x80100040
             --ddr3-fault 1020000:read-timeout --ddr3-fault 2000000:fatal:dfi
        REGEX "B: correctable error corrected.*C: uncorrectable error -> access fault.*D: read timeout -> quarantine.*E: cold reset \\+ re-initialization.*F: fatal hold -> core reset by hart 1 -> cold reset -> re-initialization.*RESULT PASS")
    # The preinitialized boot (default) as firmware sees it.
    fx1_firmware(ddr3_preinit SOURCES ${_ddr3_dir}/preinit.c ${FX1_FW_DDR3_SOURCES}
        INCLUDES ${FX1_FW_DDR3_INCLUDES} DEFINES FAULT_CE_US=20000 FAULT_UE_US=21000
        DEPENDS ${FX1_FW_DDR3_DEPENDS})
    foreach(quantum 1000 10000)
        fx1_expect_test(ddr3_preinit_q${quantum}ns IMAGE ddr3_preinit RC 0 TIMEOUT_MS 200
            ARGS --quantum-ns ${quantum} --ddr3-fault 20000:ce:0x90000100 --ddr3-fault 21000:ue:0x90000140
            REGEX "DDR3 preinit done.*A: platform-initialized DDR3 matches.*B: both harts.*C: correctable.*D: uncorrectable.*E: self-refresh and automatic wake.*RESULT PASS")
    endforeach()
    # Review S5-R1: a failed wake must not stop simulated time; recovery by the other hart.
    fx1_rom_firmware(ddr3_power_recovery SOURCES ${_ddr3_dir}/power_recovery.c)
    fx1_expect_test(ddr3_power_recovery IMAGE ddr3_power_recovery RC 0 TIMEOUT_MS 3000
        ARGS --ddr-boot firmware
        REGEX "wake timeout -> automatic wake denied, retried with back-off -> cold reset by hart 1.*re-initialized after the failed wake.*RESULT PASS")
    fx1_rom_firmware(ddr3_wake_watchdog SOURCES ${_ddr3_dir}/wake_watchdog.c)
    fx1_expect_test(ddr3_wake_watchdog IMAGE ddr3_wake_watchdog RC 2 TIMEOUT_MS 2000
        ARGS --ddr-boot firmware
        REGEX "wake watchdog: DDR read with a failing wake.*RESULT TIMEOUT after 2000 ms")
    # Review S5-R2/R3: CPU reservations follow DDR storage, not bus names.
    fx1_rom_firmware(ddr3_atomic_lifecycle SOURCES ${_ddr3_dir}/atomic_lifecycle.c)
    fx1_expect_test(ddr3_atomic_lifecycle IMAGE ddr3_atomic_lifecycle RC 0 TIMEOUT_MS 4000
        ARGS --ddr-boot firmware
        REGEX "B: cold reset \\+ initialization voids.*C: core reset \\+ reinitialization voids.*D: CSR-driven reinitialization voids.*E: a region commit voids.*by DDR3 reset/remap [1-9].*RESULT PASS")
    fx1_firmware(ddr3_atomic_alias SOURCES ${_ddr3_dir}/atomic_alias.c ${_at_dir}/atomic_common.c
        ${FX1_FW_DDR3_SOURCES} INCLUDES ${_at_dir} ${FX1_FW_DDR3_INCLUDES}
        DEPENDS ${_at_dir}/atomic_common.h ${FX1_FW_DDR3_DEPENDS})
    foreach(quantum 1000 10000)
        fx1_expect_test(ddr3_atomic_alias_q${quantum}ns IMAGE ddr3_atomic_alias RC 0 TIMEOUT_MS 500
            ARGS --quantum-ns ${quantum}
            REGEX "A: aliases share data.*B: hart store through the alias -> SC fails.*C: DMA write through the alias -> SC fails.*D: no DMA write through the alias lost.*device writes held [1-9][0-9]*.*RESULT PASS")
    endforeach()
    # Preinit order from a BootROM entry: the CPU starts after scrub and preload.
    fx1_rom_firmware(ddr3_release_order SOURCES ${_ddr3_dir}/release_order.c)
    set(_ddr3_preload ${CMAKE_CURRENT_BINARY_DIR}/ddr3_preload.txt)
    file(WRITE ${_ddr3_preload} "FX1 DDR3 preload check: scrub -> preload -> CPU\n")
    fx1_expect_test(ddr3_release_order IMAGE ddr3_release_order RC 0 TIMEOUT_MS 200
        ARGS --load 0x80600000:${_ddr3_preload}
        REGEX "CPUs released at .*preinit order: scrub -> preload -> CPU.*RESULT PASS")
    # BootROM loader + an application copied to DDR after readiness.
    fx1_boot_image(boot_hello APP hello_2hart)
    fx1_expect_test(ddr3_boot_hello IMAGE boot_hello RC 0 TIMEOUT_MS 3000 ARGS --ddr-boot firmware
        REGEX "boot: DDR3 ready.*boot: starting the application.*Hello from FX1 hart 0.*hart 1 up.*RESULT PASS")
    fx1_boot_image(boot_freertos APP freertos_cli)
    fx1_expect_test(ddr3_boot_freertos_cli IMAGE boot_freertos RC 0 TIMEOUT_MS 5000
        ARGS --ddr-boot firmware --uart0-rx-file ${_rtos_dir}/tests/cli_smoke.txt
             --uart0-rx-delay-us 1000000 ${_rtos_rx}
        REGEX "boot: DDR3 ready.*boot: starting the application.*total: [0-9]+ checks, 0 failures -> PASS.*root@fx1:~# .*selftest: PASS.*poweroff: 0 failed.*RESULT PASS")
    # Bring-up failures are reported from BootROM/SRAM (UART + sim-control).
    fx1_boot_image(boot_hello_short_wait APP hello_2hart DEFINES BOOT_READY_TIMEOUT_MS=100)
    fx1_expect_test(ddr3_boot_ready_timeout IMAGE boot_hello_short_wait RC 1 TIMEOUT_MS 3000
        ARGS --ddr-boot firmware REGEX "DDR3 bring-up failed:.*readiness timeout.*RESULT FAIL code=0xd304")
    fx1_expect_test(ddr3_boot_init_failure IMAGE boot_hello RC 1 TIMEOUT_MS 3000
        ARGS --ddr-boot firmware --ddr3-fault 0:phy-fail
        REGEX "DDR3 bring-up failed:.*initialization failed.*RESULT FAIL code=0xd305")
    fx1_expect_test(ddr3_boot_scrub_fatal IMAGE boot_hello RC 1 TIMEOUT_MS 3000
        ARGS --ddr-boot firmware --ddr3-fault 0:fatal:scrub
        REGEX "DDR3 bring-up failed:.*fatal event.*RESULT FAIL code=0xd306")
    # A DDR image cannot be booted with --ddr-boot firmware (nothing would load it).
    fx1_expect_test(ddr3_boot_ddr_image_refused IMAGE hello_2hart RC 3 TIMEOUT_MS 200
        ARGS --ddr-boot firmware REGEX "ERROR .*with --ddr-boot firmware the DDR is not initialized")
else()
    fx1_firmware(hello_2hart SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/tests/hello_2hart/main.c)
endif()
