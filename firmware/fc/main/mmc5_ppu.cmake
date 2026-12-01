# Insert MMC5 hooks into the pinned Nofrendo PPU without changing the external checkout.
set(ppu_source "${core}/nes/nes_ppu.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ppu_source}")
file(READ "${ppu_source}" ppu)
string(REPLACE "\r\n" "\n" ppu "${ppu}")

function(replace_ppu_fragment before after)
    string(FIND "${ppu}" "${before}" offset)
    if(offset LESS 0)
        message(FATAL_ERROR "Nofrendo PPU differs from the pinned version: ${before}")
    endif()
    string(REPLACE "${before}" "${after}" ppu "${ppu}")
    set(ppu "${ppu}" PARENT_SCOPE)
endfunction()

replace_ppu_fragment(
    "   tile_count = 33;"
    "   const bool extended_bg = fc_mmc5_bg_begin(ppu->obj_height);\n   tile_count = 33;")
replace_ppu_fragment(
    "      draw_bgtile(bmp_ptr, data_ptr[0], data_ptr[8], ppu->palette + col_high);"
    [=[      uint8 palette_offset = col_high;
      if (extended_bg)
         data_ptr = (uint8 *)fc_mmc5_bg_tile(refresh_vaddr + x_tile, tile_index,
                                             (ppu->vaddr >> 12) & 7, &palette_offset);
      draw_bgtile(bmp_ptr, data_ptr[0], data_ptr[8], ppu->palette + palette_offset);]=])
replace_ppu_fragment(
    "   if (true == ppu->drawsprites && true == draw_flag)"
    "   fc_mmc5_sprite_begin(ppu->obj_height);\n   if (true == ppu->drawsprites && true == draw_flag)")

set(mmc5_ppu_source "${CMAKE_CURRENT_BINARY_DIR}/nes_ppu_mmc5.c")
file(CONFIGURE OUTPUT "${mmc5_ppu_source}" CONTENT "#include \"fc_mappers.h\"\n${ppu}" @ONLY)
