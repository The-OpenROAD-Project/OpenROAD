# CUGR: remove_buffers on global-routing parasitics inside a
# global_route -start_incremental bracket. The bracket and the resizer's own
# incremental route each forward every buffer removal to the router, which
# grafts the removed net's tree into the surviving net once; grafting it twice
# makes a cycle in the tree. Moving b2 then reroutes the merged nets.
# remove_buffers1.def: in1 -> b3 -> n1 -> b2 -> n2 -> b1 -> n3 -> b4 -> out1
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def remove_buffers1.def

set_global_routing_layer_adjustment metal2 0.8
set_global_routing_layer_adjustment metal3 0.7
set_global_routing_layer_adjustment * 0.5
set_routing_layers -signal metal2-metal8 -clock metal3-metal8

global_route -use_cugr
estimate_parasitics -global_routing

global_route -start_incremental
remove_buffers b1 b3
global_route -end_incremental

global_route -start_incremental
set b2 [[ord::get_db_block] findInst b2]
lassign [$b2 getLocation] x y
$b2 setLocation [expr { $x + 8000 }] $y
global_route -end_incremental
puts "pass"
