# repair_design re-checks the driver slew after inserting Steiner repeaters and
# resizes the driver if a violation remains.
#
# On repair_slew10 with a 5.5 ps max_transition, u2 is first upsized to BUF_X2
# and repeaters are inserted on its net.  Repeater insertion changes the
# driver's load, so the post-repeater re-check finds u2 still violating and
# upsizes it again to BUF_X4.  Without the re-check u2 stops at BUF_X2.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_slew10.def
set_max_transition 0.0055 [current_design]

set_wire_rc -resistance 3.574e-02 -capacitance 7.516e-02
estimate_parasitics -placement

proc master { inst_name } {
  return [[[[ord::get_db_block] findInst $inst_name] getMaster] getName]
}

check "driver u2 starts at BUF_X1" { master u2 } BUF_X1
repair_design
check "post-repeater re-check upsizes the driver u2 past BUF_X2" \
  { master u2 } BUF_X4

exit_summary
