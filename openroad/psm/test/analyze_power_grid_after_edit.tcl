# Check that analyze_power_grid invalidates its cached network after pin
# disconnect/connect and instance destruction
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def Nangate45_data/gcd.def
read_liberty Nangate45/Nangate45_typ.lib
read_sdc Nangate45_data/gcd.sdc

set block [ord::get_db_block]
set inst [$block findInst _440_]
set vdd [$block findNet VDD]
set iterm [$inst findITerm VDD]

set vss [$block findNet VSS]
set vss_iterm [$inst findITerm VSS]

set_pdnsim_inst_power -inst _440_ -power 1e-3
analyze_power_grid -net VDD -allow_reuse

# Unrelated supply net (VSS) edit leaves the cached VDD solver intact (reuses solution)
$vss_iterm disconnect
$vss_iterm connect $vss
analyze_power_grid -net VDD -allow_reuse

$iterm disconnect
analyze_power_grid -net VDD -allow_reuse

$iterm connect $vdd
analyze_power_grid -net VDD -allow_reuse

set voltage_file [make_result_file analyze_power_grid_after_edit-voltage.rpt]
odb::dbInst_destroy $inst
analyze_power_grid -net VDD -voltage_file $voltage_file
