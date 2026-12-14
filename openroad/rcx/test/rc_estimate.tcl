# rc_estimate writes the LO and HI capacitance bounds of each routing layer
# and corner. A model file without process corners is rejected.
source helpers.tcl

read_lef sky130hs/sky130hs.tlef

set prefix [make_result_file rc_estimate]
rcx::rc_estimate rcx_v2/data/3corners.rcx.model $prefix

# Print the layer, corner, and bound name of each line.
set f [open $prefix.estimate.wire.rc r]
while { [gets $f line] >= 0 } {
  puts [lrange $line 0 5]
}
close $f

catch { rcx::rc_estimate sky130hs/sky130hs.rcx_rules $prefix }
