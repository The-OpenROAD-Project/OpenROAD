# Check that check_power_grid and analyze_power_grid handle a strap that
# nothing connects to.  It is on the highest layer of the net, so the
# connectivity check starts from it, and it is too short to hold more than
# one node.
#
# VDD also has a rail, so it must be reported as open.  VSS is only the
# strap, so all of it is connected and it can be analyzed, with and without
# a source resistance.
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def check_power_grid_isolated_strap.def
read_liberty Nangate45/Nangate45_typ.lib

foreach net {VDD VSS} {
  catch { check_power_grid -net $net -dont_require_terminals } err
  puts $err
}

foreach resistance {0 10} {
  set_pdnsim_source_settings -external_resistance $resistance
  analyze_power_grid -net VSS -enable_em
}
