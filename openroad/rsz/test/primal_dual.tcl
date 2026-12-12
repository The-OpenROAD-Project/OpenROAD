# Coverage for rsz PrimalDualPolicy.
# Runs the PRIMAL_DUAL phase and checks the log and slack against a golden.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup2.def
read_sdc repair_setup2.sdc

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

repair_timing -setup -phases PRIMAL_DUAL
report_worst_slack -max -digits 3
