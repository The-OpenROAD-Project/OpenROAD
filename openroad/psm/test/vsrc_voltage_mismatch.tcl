# Warn when a voltage used in the analysis is not the library voltage
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def Nangate45_data/gcd.def
read_liberty Nangate45/Nangate45_slow.lib
read_sdc Nangate45_data/gcd.sdc

# Only the source file differs
analyze_power_grid -vsrc Vsrc_gcd_vdd.loc -net VDD

# Both differ, by the same voltage: one warning
set_pdnsim_net_voltage -net VDD -voltage 1.1
analyze_power_grid -vsrc Vsrc_gcd_vdd.loc -net VDD

# The ground net uses the voltage of the power net for its currents
analyze_power_grid -vsrc Vsrc_gcd_vss.loc -net VSS

# Matching the library clears the warning
set_pdnsim_net_voltage -net VDD -voltage 0.95
analyze_power_grid -net VDD
