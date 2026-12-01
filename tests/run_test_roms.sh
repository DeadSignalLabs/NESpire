#!/usr/bin/env bash
# Runs the blargg-protocol test ROMs through rom_test and reports each.
#   run_test_roms.sh <rom_test binary> <nes-test-roms folder>
#   run_test_roms.sh --list          print the ROM paths (for the fetcher)
set -uo pipefail

roms=(
  instr_test-v5/rom_singles/01-basics.nes
  instr_test-v5/rom_singles/02-implied.nes
  instr_test-v5/rom_singles/03-immediate.nes
  instr_test-v5/rom_singles/04-zero_page.nes
  instr_test-v5/rom_singles/05-zp_xy.nes
  instr_test-v5/rom_singles/06-absolute.nes
  instr_test-v5/rom_singles/07-abs_xy.nes
  instr_test-v5/rom_singles/08-ind_x.nes
  instr_test-v5/rom_singles/09-ind_y.nes
  instr_test-v5/rom_singles/10-branches.nes
  instr_test-v5/rom_singles/11-stack.nes
  instr_test-v5/rom_singles/12-jmp_jsr.nes
  instr_test-v5/rom_singles/13-rts.nes
  instr_test-v5/rom_singles/14-rti.nes
  instr_test-v5/rom_singles/15-brk.nes
  instr_test-v5/rom_singles/16-special.nes
  ppu_vbl_nmi/rom_singles/01-vbl_basics.nes
  ppu_vbl_nmi/rom_singles/02-vbl_set_time.nes
  ppu_vbl_nmi/rom_singles/03-vbl_clear_time.nes
  ppu_vbl_nmi/rom_singles/04-nmi_control.nes
  ppu_vbl_nmi/rom_singles/05-nmi_timing.nes
  ppu_vbl_nmi/rom_singles/06-suppression.nes
  ppu_vbl_nmi/rom_singles/07-nmi_on_timing.nes
  ppu_vbl_nmi/rom_singles/08-nmi_off_timing.nes
  ppu_vbl_nmi/rom_singles/09-even_odd_frames.nes
  ppu_vbl_nmi/rom_singles/10-even_odd_timing.nes
  ppu_open_bus/ppu_open_bus.nes
  oam_read/oam_read.nes
  apu_test/rom_singles/1-len_ctr.nes
  apu_test/rom_singles/2-len_table.nes
  apu_test/rom_singles/3-irq_flag.nes
  apu_test/rom_singles/4-jitter.nes
  apu_test/rom_singles/5-len_timing.nes
  apu_test/rom_singles/6-irq_flag_timing.nes
  apu_test/rom_singles/7-dmc_basics.nes
  apu_test/rom_singles/8-dmc_rates.nes
  cpu_interrupts_v2/rom_singles/1-cli_latency.nes
  cpu_interrupts_v2/rom_singles/2-nmi_and_brk.nes
  cpu_interrupts_v2/rom_singles/3-nmi_and_irq.nes
  cpu_interrupts_v2/rom_singles/4-irq_and_dma.nes
  cpu_interrupts_v2/rom_singles/5-branch_delays_irq.nes
  sprdma_and_dmc_dma/sprdma_and_dmc_dma.nes
  sprdma_and_dmc_dma/sprdma_and_dmc_dma_512.nes
  mmc3_test_2/rom_singles/1-clocking.nes
  mmc3_test_2/rom_singles/2-details.nes
  mmc3_test_2/rom_singles/3-A12_clocking.nes
  mmc3_test_2/rom_singles/4-scanline_timing.nes
  mmc3_test_2/rom_singles/5-MMC3.nes
  # Multi-test bundles: the same tests on MMC1 boards, bank-switching
  # between them.
  instr_test-v5/all_instrs.nes
  instr_misc/instr_misc.nes
  instr_timing/instr_timing.nes
  apu_test/apu_test.nes
  cpu_interrupts_v2/cpu_interrupts.nes
  ppu_vbl_nmi/ppu_vbl_nmi.nes
  # 6-MMC3_alt is left out: it tests the MMC3A's IRQ, which only an NES 2.0
  # header (submapper 4) selects, and this ROM's iNES header can't. It
  # passes when re-headed that way.
)
# Tests that show their result on screen instead of at $6000 (older ones,
# and CNROM ones, which have no RAM there).
# Run for a while and saved as PPM next to the ROM, for a person to read.
screen_roms=(
  cpu_dummy_reads/cpu_dummy_reads.nes
  ppu_read_buffer/test_ppu_read_buffer.nes
  sprite_hit_tests_2005.10.05/01.basics.nes
  sprite_hit_tests_2005.10.05/02.alignment.nes
  sprite_hit_tests_2005.10.05/03.corners.nes
  sprite_hit_tests_2005.10.05/04.flip.nes
  sprite_hit_tests_2005.10.05/05.left_clip.nes
  sprite_hit_tests_2005.10.05/06.right_edge.nes
  sprite_hit_tests_2005.10.05/07.screen_bottom.nes
  sprite_hit_tests_2005.10.05/08.double_height.nes
  sprite_hit_tests_2005.10.05/09.timing_basics.nes
  sprite_hit_tests_2005.10.05/10.timing_order.nes
  sprite_hit_tests_2005.10.05/11.edge_timing.nes
  sprite_overflow_tests/1.Basics.nes
  sprite_overflow_tests/2.Details.nes
  sprite_overflow_tests/3.Timing.nes
  sprite_overflow_tests/4.Obscure.nes
  sprite_overflow_tests/5.Emulator.nes
  dmc_dma_during_read4/dma_2007_read.nes
  dmc_dma_during_read4/dma_2007_write.nes
  dmc_dma_during_read4/dma_4016_read.nes
  dmc_dma_during_read4/double_2007_read.nes
  dmc_dma_during_read4/read_write_2007.nes
  240pee/240pee.nes
)

if [ "${1:-}" = "--list" ]; then
  printf '%s\n' "${roms[@]}" "${screen_roms[@]}"
  exit 0
fi

bin="$1"
dir="$2"
pass=0
fail=0
missing=0
for rom in "${roms[@]}"; do
  if [ ! -f "$dir/$rom" ]; then
    missing=$((missing + 1))
    continue
  fi
  out="$("$bin" "$dir/$rom" 2>&1)"
  if [ $? -eq 0 ]; then
    pass=$((pass + 1))
    echo "PASS $rom"
  else
    fail=$((fail + 1))
    echo "FAIL $rom"
    printf '%s\n' "$out" | sed 's/^/     /'
  fi
done
# Save states: one ROM per board. Save, run on, load (also on a freshly
# powered-on console) and replay; everything must come out the same.
state_roms=(
  instr_test-v5/rom_singles/01-basics.nes         # NROM
  apu_test/apu_test.nes                           # MMC1
  240pee/240pee.nes                               # UxROM
  mmc3_test_2/rom_singles/4-scanline_timing.nes   # MMC3, mid-IRQ test
  dmc_dma_during_read4/dma_2007_read.nes          # DMC DMA in flight
)
for rom in "${state_roms[@]}"; do
  [ -f "$dir/$rom" ] || continue
  out="$("$bin" "$dir/$rom" --state-check 137 2>&1)"
  if [ $? -eq 0 ]; then
    pass=$((pass + 1))
    echo "PASS state $rom"
  else
    fail=$((fail + 1))
    echo "FAIL state $rom"
    printf '%s\n' "$out" | sed 's/^/     /'
  fi
done
for rom in "${screen_roms[@]}"; do
  [ -f "$dir/$rom" ] || continue
  "$bin" "$dir/$rom" --frames 1500 --ppm "$dir/${rom%.nes}.ppm" >/dev/null 2>&1
done
echo "screen tests saved as $dir/<test>.ppm"
echo "$pass passed, $fail failed, $missing missing (fetch with tests/fetch_test_roms.sh)"
[ "$fail" -eq 0 ] && [ "$pass" -gt 0 ]
