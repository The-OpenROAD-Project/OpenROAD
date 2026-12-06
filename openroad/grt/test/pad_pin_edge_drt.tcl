# DRT prefers the pad pin access points at the pad's core-facing edge, where
# global routing connects the pad pin, and reaches the bond-pad port through
# the pad pin instead of patching a guide across the pad.
source "helpers.tcl"
# Suppress DRT init logging: region/guide query sizes are a function of the
# exact route geometry, not the contract this test locks.
suppress_message DRT 33
suppress_message DRT 36
suppress_message DRT 167
suppress_message DRT 168
suppress_message DRT 178
suppress_message DRT 179
suppress_message DRT 349
read_lef "gf180/gf180mcu_6LM_1TM_9K_7t_tech.lef"
read_lef "gf180/gf180mcu_fd_sc_mcu7t5v0.lef"
read_lef "pad_pin_edge.lef"
read_def "pad_pin_edge.def"
make_tracks

set_routing_layers -signal Metal2-Metal5

pin_access -verbose 0

set block [ord::get_db_block]
foreach inst_name {pad pad2 pad3 pad4} {
  set inst [$block findInst $inst_name]
  lassign [$inst getLocation] inst_x inst_y
  foreach ap [[$inst findITerm ASIG5V] getPrefAccessPoints] {
    lassign [$ap getPoint] ap_x ap_y
    puts "$inst_name preferred AP: [[$ap getLayer] getName]\
      ([expr { $inst_x + $ap_x }], [expr { $inst_y + $ap_y }])"
  }
}

global_route

set guide_file [make_result_file pad_pin_edge_drt.guide]
detailed_route -verbose 0 -save_guide_updates
write_guides $guide_file

diff_files pad_pin_edge_drt.guideok $guide_file
