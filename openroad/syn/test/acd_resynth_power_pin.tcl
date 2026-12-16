# The function of POWER_AND reads a power pin, so it can't be evaluated over
# the cell's inputs. It must be left alone instead of being taken for a
# constant, which would drop ra from the logic driving ry.
read_liberty Nangate45/Nangate45_typ.lib
read_liberty acd_resynth_power_pin.lib
read_lef Nangate45/Nangate45.lef
read_lef acd_resynth_power_pin.lef
read_verilog acd_resynth_power_pin.v
link_design top

create_clock -period 0.05 [get_ports clk]

syn::acd_resynth -apply

foreach reg {ra rb rc} {
  set fanin [get_fanin -to [get_pins ry/D] -flat -startpoints_only]
  set found [expr { [lsearch [lmap pin $fanin { get_full_name $pin }] $reg/CK] != -1 }]
  puts "$reg drives ry: $found"
}
