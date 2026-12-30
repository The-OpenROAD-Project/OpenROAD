# add_sroute_connect reports an error when it can't find the wires it needs
source "helpers.tcl"

read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130_fd_sc_hd_merged.lef
read_lef sky130_temp_sensor/srouteHEADER.lef
read_lef sky130_temp_sensor/srouteSLC.lef

read_def sky130_temp_sensor/4_cts.def

proc try_sroute { args } {
  catch {
    add_sroute_connect \
      -net "VIN" \
      -cut_pitch {200 200} \
      -fixed_vias {M3M4_PR_M} \
      -metalwidths {1000 1000} \
      -metalspaces {800} \
      -ongrid {met3 met4} \
      -insts "temp_analog_1.a_header_0" \
      {*}$args
  } err
  puts $err
}

# No outer net given
try_sroute -layers {met1 met4}
# Outer net that doesn't exist
try_sroute -layers {met1 met4} -outerNet "NO_SUCH_NET"
# Layer without a stripe
try_sroute -layers {li1 met4} -outerNet "VDD"
# Outer net without any special wires
try_sroute -layers {met1 met4} -outerNet "CLK_REF"
