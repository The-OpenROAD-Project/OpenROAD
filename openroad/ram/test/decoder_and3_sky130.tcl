# Row decoder with 300 words: 9 row bits, split 5 + 4, and the 5-bit half
# predecodes in three groups (2 + 2 + 1) with AND3s. Every address raises
# only its own word line, and the words read back what was written.

source "helpers.tcl"
source "ram_sim.tcl"

read_liberty sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130_fd_sc_hd_merged.lef

generate_ram_netlist -mask_size 2 -word_size 2 -num_words 300 -rw_ports 1 \
  -storage_cell sky130_fd_sc_hd__dfxtp_1

set and3 [llength [ram_sim::insts_of sky130_fd_sc_hd__and3*]]
ram_sim::check { $and3 > 0 } "no AND3s in a decoder of 9 row bits"

ram_sim::load
ram_sim::check_word_lines addr_rw 300 0
ram_sim::exercise {
  words 300 bits 2
  writes {{addr_rw D {we[0]}}}
  reads {{addr_rw Q}}
}

puts "pass"
