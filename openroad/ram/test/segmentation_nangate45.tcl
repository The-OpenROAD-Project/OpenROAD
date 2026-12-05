# -bit_read_rows_per_segment 16 on a 64-word RAM: every bit line in four
# segments of 16 rows, one tristate per segment and bit driving the bit
# line, and every word reads back what was written.
source "helpers.tcl"
source "ram_sim.tcl"
source "routed.tcl"

routed::read_nangate45

# metal5 straps above the metal4 ones: with routed::nangate45's metal3
# straps a block this tall leaves rails unconnected
set args [dict merge $routed::nangate45 {-hor_layer {metal5 0.14 8}
  -mask_size 8 -word_size 8 -num_words 64 -rw_ports 1 -storage_cell DFF_X1}]

generate_ram {*}$args -bit_read_rows_per_segment 16
routed::check

set segment_tristates 0
foreach inst [[ord::get_db_block] getInsts] {
  if { [string match "*obuf_w*" [$inst getName]] } {
    incr segment_tristates
  }
}
if { $segment_tristates != 4 * 8 } {
  error "$segment_tristates segment tristates, not 4 segments of 8 bits"
}

ram_sim::load
ram_sim::exercise {
  words 64 bits 8
  writes {{addr_rw D {we[0]}}}
  reads {{addr_rw Q}}
  cycles 400
}

puts "pass"
