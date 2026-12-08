# left/right rows too far away from instance -> fails
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_def fragmented_row03.def
set_debug_level DPL negotiation_check 1
catch { detailed_placement } msg
puts $msg
catch { check_placement -verbose } error
puts $error

set def_file [make_result_file fragmented_row03.def]
write_def $def_file
diff_files $def_file fragmented_row03.defok
