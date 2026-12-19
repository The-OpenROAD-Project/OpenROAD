# Check that check_power_grid handles a strap that nothing connects to.  It
# is on the highest layer of the net, so the connectivity check starts from
# it, and it is too short to hold more than one node.
#
# VDD also has a rail, so it must be reported as open.  VSS is only the
# strap, so all of it is connected.
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def check_power_grid_isolated_strap.def

foreach net {VDD VSS} {
  catch { check_power_grid -net $net -dont_require_terminals } err
  puts $err
}
