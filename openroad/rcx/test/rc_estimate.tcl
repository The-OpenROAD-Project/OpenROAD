# rc_estimate writes the LO and HI capacitance bounds of each routing layer
# and corner, and rejects inputs it can't use.
source helpers.tcl

set model rcx_v2/data/3corners.rcx.model
set prefix [make_result_file rc_estimate]

# No technology loaded.
catch { rcx::rc_estimate $model $prefix }

read_lef sky130hs/sky130hs.tlef

rcx::rc_estimate $model $prefix

# Print the layer, corner, and bound name of each line.
set f [open $prefix.estimate.wire.rc r]
while { [gets $f line] >= 0 } {
  puts [lrange $line 0 5]
}
close $f

# Model file without process corners.
catch { rcx::rc_estimate sky130hs/sky130hs.rcx_rules $prefix }

# Model file with 40 process corners but data for 3.
catch { rcx::rc_estimate rc_estimate_40corners.rcx.model $prefix }

# Model file with process corners but no routing layer data.
catch { rcx::rc_estimate rc_estimate_no_layers.rcx.model $prefix }

# Output file that can't be created.
catch { rcx::rc_estimate $model /nonexistent/rc_estimate }

# Routing layer above the 6 layers the model has data for.
odb::dbTechLayer_create [[ord::get_db] getTech] met6 ROUTING
rcx::rc_estimate $model $prefix
set f [open $prefix.estimate.wire.rc r]
puts "[llength [split [string trim [read $f]] "\n"]] bound lines"
close $f
