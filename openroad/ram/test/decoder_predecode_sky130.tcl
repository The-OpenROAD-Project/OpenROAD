# Row decoder with a non-power-of-2 word count: 17 words take 5 row bits,
# split 3 + 2, the 3-bit half predecoded again (2 + 1). Every address
# raises only its own word line, and every word reads back what was
# written. All the ANDs are AND2s: AND3s start at 9 row bits.

source "helpers.tcl"
source "ram_sim.tcl"

read_liberty sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130_fd_sc_hd_merged.lef

generate_ram_netlist -mask_size 4 -word_size 4 -num_words 17 -rw_ports 1 \
  -storage_cell sky130_fd_sc_hd__dfxtp_1

set and3 [llength [ram_sim::insts_of sky130_fd_sc_hd__and3*]]
ram_sim::check { $and3 == 0 } "$and3 AND3s, expected none below 9 row bits"

ram_sim::load
ram_sim::check_word_lines addr_rw 17 0
ram_sim::exercise {
  words 17 bits 4
  writes {{addr_rw D {we[0]}}}
  reads {{addr_rw Q}}
}

puts "pass"
