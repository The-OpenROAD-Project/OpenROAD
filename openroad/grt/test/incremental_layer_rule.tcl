# global_route -incremental_layer_rule keep holds a rerouted net to the
# layers of its route, where stock routes it on the lowest layers; an unknown
# rule is an error.
source "helpers.tcl"
read_lef "Nangate45/Nangate45.lef"
read_def "gcd.def"

set block [ord::get_db_block]
set tech [ord::get_db_tech]

# Lowest routing level that carries at least a tenth of the wire of the
# net's global route, which leaves out the short wires to its pins.
proc lowest_wire_level { net } {
  set lengths [grt::route_layer_lengths $net]
  set level_lengths {}
  for { set level 1 } { $level <= 10 } { incr level } {
    set layer [$::tech findRoutingLayer $level]
    lappend level_lengths [lindex $lengths [$layer getNumber]]
  }
  set total [tcl::mathop::+ {*}$level_lengths]
  for { set level 1 } { $level <= 10 } { incr level } {
    if { [lindex $level_lengths [expr { $level - 1 }]] * 10 >= $total } {
      return $level
    }
  }
  return 0
}

# A two-pin net across the die, routed on metal6 and up as a non-leaf clock
# net.
set net [$block findNet "net48"]
$net setSigType CLOCK
set_routing_layers -signal metal2-metal10 -clock metal6-metal10
global_route
check "the net is routed on its clock layers" { lowest_wire_level $net } 6

check_error "an unknown rule is an error" {
  global_route -start_incremental -incremental_layer_rule upward
} GRT-0313

# Moves a cell of the net with the clock layers lowered, so that the reroute
# may use every signal layer.
proc reroute { rule } {
  set_routing_layers -signal metal2-metal10 -clock metal2-metal10
  global_route -start_incremental -incremental_layer_rule $rule
  set inst [[lindex [$::net getITerms] 0] getInst]
  lassign [$inst getLocation] x y
  $inst setLocation [expr { $x + 20000 }] $y
  global_route -end_incremental -incremental_layer_rule $rule
}

reroute keep
check "keep: the rerouted net keeps the layers of its route" {
  lowest_wire_level $net
} 6

set_routing_layers -signal metal2-metal10 -clock metal6-metal10
global_route
reroute stock
check "stock: the rerouted net drops below the layers of its route" {
  expr { [lowest_wire_level $net] < 6 }
} 1

exit_summary
