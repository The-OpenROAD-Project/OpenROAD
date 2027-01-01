# -periphery unplaced with -bit_folds and -zero_word: only the periphery is
# left unplaced, not the storage or the read trees. The zero word's read tree
# cells are made right after a fold that shares its word's select cell.

source "helpers.tcl"
source "ram_sim.tcl"
source "routed.tcl"

routed::read_asap7

generate_ram_netlist \
  -mask_size 4 -word_size 8 -num_words 8 -r_ports 2 -w_ports 1 \
  -storage_cell DFFHQNx1_ASAP7_75t_R -bit_folds 2 -zero_word 3 \
  -periphery unplaced -pin_layer M4

set core 0
foreach inst [[ord::get_db_block] getInsts] {
  set name [$inst getName]
  set is_flop [string match DFF* [[$inst getMaster] getName]]
  if { [string match read_* $name] || ([string match storage_* $name] && $is_flop) } {
    incr core
    ram_sim::check { [$inst isPlaced] } "core cell $name is not placed"
  } elseif { [string match decoder* $name] } {
    ram_sim::check { ![$inst isPlaced] } "periphery $name is placed"
  }
}
ram_sim::check { $core > 7 * 8 } "only $core core cells: no read trees"

puts "pass"
