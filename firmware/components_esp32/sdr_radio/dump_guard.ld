/* SPDX-License-Identifier: GPL-3.0-or-later. From ESPARGOS esp-sdr main/targets/esp32/sram_guard.ld. */
ASSERT(_iram_end <= 0x400a8000, "capture area overlaps IRAM")
ASSERT(_data_end <= 0x3ffe8000, "capture area overlaps .data")
ASSERT(_bss_end <= 0x3ffe8000, "capture area overlaps .bss")
