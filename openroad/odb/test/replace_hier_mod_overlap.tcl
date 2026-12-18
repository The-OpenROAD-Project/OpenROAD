# replace_hier_module refuses a module that contains the instance or that
# the instance contains, and leaves the design unchanged.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog replace_hier_mod_overlap.v
link_design top -hier

set before [make_result_file replace_hier_mod_overlap_before.v]
write_verilog $before

proc try_swap { instance module } {
  puts "### replace_hier_module $instance $module"
  replace_hier_module $instance $module
  set after [make_result_file replace_hier_mod_overlap_after.v]
  write_verilog $after
  diff_files $::before $after
}

# The new module contains the instance.
try_swap outer/mid Outer
try_swap outer/mid/inner Mid
try_swap outer/mid/inner Outer

# The instance contains the new module.
try_swap outer Mid
try_swap outer Inner
try_swap outer/mid Inner
