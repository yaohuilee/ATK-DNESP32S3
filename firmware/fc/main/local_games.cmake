set(FC_ASSETS "${PROJECT_DIR}/.local" CACHE PATH "Local Nofrendo checkout directory")
set(core "${FC_ASSETS}/nes-core-size/nofrendo")
if(NOT EXISTS "${core}/mappers/map004.c")
    message(FATAL_ERROR "FC_TEST_GAMES requires FC_ASSETS/nes-core-size. See firmware/fc/README.md.")
endif()

include(mmc5_ppu.cmake)
set(apu_source "${core}/sndhrdw/nes_apu.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${apu_source}")
file(READ "${apu_source}" apu)
foreach(local_state IN ITEMS "static int sreg = 0x4000" "static int32 prev_sample = 0")
    string(FIND "${apu}" "   ${local_state};" offset)
    if(offset LESS 0)
        message(FATAL_ERROR "Nofrendo APU differs from the pinned version: ${local_state}")
    endif()
    string(REPLACE "   ${local_state};" "" apu "${apu}")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/nes_apu_state_source.c"
    CONTENT "#include <noftypes.h>\nstatic int sreg = 0x4000;\nstatic int32 prev_sample;\n${apu}" @ONLY)
set(opll "${PROJECT_DIR}/third_party/emu2413")
set(nes_sources
    "${core}/bitmap.c" "${core}/log.c"
    "${core}/cpu/nes6502.c" fc_game_core.c
    "${core}/nes/nes_rom.c" "${mmc5_ppu_source}"
    "${core}/nes/nes_mmc.c" "${core}/nes/nes_pal.c"
    fc_state_input.c fc_state_apu.c
    "${core}/mappers/map000.c" "${core}/mappers/map002.c"
    "${core}/mappers/map003.c" fc_state_mmc3.c "${core}/sndhrdw/mmc5_snd.c")
target_sources(${COMPONENT_LIB} PRIVATE board_io.c fc_game.c fc_roms.c fc_saves.c display.c headphones.c menu.c ${nes_sources})
target_sources(${COMPONENT_LIB} PRIVATE fc_mmc5.c fc_vrc7.c fc_state.c "${opll}/emu2413.c")
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" "${core}" "${core}/mappers" "${core}/cpu" "${core}/nes"
    "${core}/sndhrdw" "${core}/libsnss" "${opll}")
target_compile_definitions(${COMPONENT_LIB} PRIVATE FC_TEST_GAMES=1 NES_VISIBLE_HEIGHT=240)
set_source_files_properties(${nes_sources} PROPERTIES COMPILE_OPTIONS "-O3;-Wno-error")
set_source_files_properties(fc_game.c display.c PROPERTIES COMPILE_OPTIONS "-O3")
set_source_files_properties("${opll}/emu2413.c" PROPERTIES COMPILE_OPTIONS "-O3")
target_add_binary_data(${COMPONENT_LIB} "${CMAKE_CURRENT_LIST_DIR}/../../selftest/main/font16.bin" BINARY)
