# A netlist resynthesized in an earlier session already holds remap names
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog gcd.v
link_design gcd

create_clock -period 0.52 [get_ports clk]

# Take the first names acd_resynth would make, an instance name taken by a
# net among them: a net and an instance cannot share a name in one Verilog
# scope.
set block [ord::get_db_block]
[$block findInst _415_] rename remap1
[$block findNet _001_] rename remap2
[$block findNet _000_] rename remap_net1

syn::acd_resynth -apply -effort 1e13

# The new instances and nets went around the taken names
if { [$block findInst remap2] != "NULL" } {
  error "an instance shares its name with net remap2"
}
if { [$block findInst remap3] == "NULL" } {
  error "no instance remap3: the instance names were not skipped past remap2"
}
if { [$block findNet remap_net2] == "NULL" } {
  error "no net remap_net2: the net names were not skipped past remap_net1"
}

report_worst_slack
report_tns
