# Warn when the source file and the instance currents use different voltages
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def Nangate45_data/gcd.def
read_liberty Nangate45/Nangate45_slow.lib
read_sdc Nangate45_data/gcd.sdc

analyze_power_grid -vsrc Vsrc_gcd_vdd.loc -net VDD

# Matching the file's voltage clears the warning
set_pdnsim_net_voltage -net VDD -voltage 1.1
analyze_power_grid -vsrc Vsrc_gcd_vdd.loc -net VDD
