# aes flow pipe cleaner
source "helpers.tcl"
source "flow_helpers.tcl"
source "sky130hs/sky130hs.vars"

set design "aes"
set top_module "aes_cipher_top"
set synth_verilog "aes_sky130hs.v"
set sdc_file "aes_sky130hs.sdc"
set die_area {0 0 2000 2000}
set core_area {30 30 1770 1770}

set slew_margin 15
set cap_margin 20

# Hold slack shifts between global route estimates and extraction.
set hold_margin 0.05

include -echo "flow.tcl"
