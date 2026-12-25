# insert_buffer before loads in two modules, where the net also feeds
# through one of the modules to an output port of the design.  The port is
# not one of the loads, so it has to stay on the net of the driver in both
# the flat and the hierarchical netlist.
source "helpers.tcl"

set test_name insert_buffer_hier_feedthru

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog $test_name.v
link_design -hier top

check_axioms

set loads [get_pins {sub/load0/A leaf/load0/A}]
set buf [insert_buffer \
  -load_pins $loads \
  -buffer_cell BUF_X1 \
  -buffer_name b_loads \
  -net_name n_loads]
puts "Inserted: [get_name $buf]"

check_axioms

set out_verilog [make_result_file "${test_name}.v"]
write_verilog $out_verilog
diff_files "${test_name}.vok" $out_verilog
