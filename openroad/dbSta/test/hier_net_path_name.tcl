# The full name of a net inside a module instance is the path of instance
# names down to it, as for a pin, and not the names of the modules.
source "helpers.tcl"
read_lef liberty1.lef
read_liberty liberty1.lib
read_verilog hier1.v
link_design top -hier

foreach pin_name { b1/r1/CP b1/u1/A b1/u2/Z b2/u2/Z b2/r1/D } {
  set net [get_nets -of_objects [get_pins $pin_name]]
  puts "$pin_name: net [get_full_name $net]"
}
