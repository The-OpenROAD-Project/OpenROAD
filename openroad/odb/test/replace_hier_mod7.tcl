# replace_hier_module copies the child module instances of the new module,
# deletes those of the old one, and connects ports to pins in child modules.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog replace_hier_mod7.v
link_design top -hier
create_clock -period 1 clk
set_debug_level ODB replace_design_check_sanity 1

proc report_modules { } {
  foreach module [[ord::get_db_block] getModules] {
    set mod_inst [$module getModInst]
    if { $mod_inst eq "NULL" } {
      puts "module [$module getName]"
    } else {
      puts "module [$module getName] of [$mod_inst getHierarchicalName]"
    }
  }
}

proc report_pins { inst_name } {
  set block [ord::get_db_block]
  set insts {}
  foreach inst [$block getInsts] {
    if { [string match "$inst_name/*" [$inst getName]] } {
      lappend insts [$inst getName]
    }
  }
  foreach name [lsort $insts] {
    foreach iterm [[$block findInst $name] getITerms] {
      set net [$iterm getNet]
      if { $net ne "NULL" } {
        puts "  [$iterm getName] [$net getName]"
      }
    }
  }
}

proc slack { pin } {
  return [format %.4f [get_property [get_pins $pin] slack_max]]
}

report_checks -through r2/D -format end
report_modules

puts "### replace_hier_module outer OuterB"
replace_hier_module outer OuterB
report_modules
report_pins outer
report_checks -through r2/D -fields input_pins
# outer is now a copy of outer2.
check "outer times as outer2" { slack r2/D } [slack r3/D]

puts "### replace_hier_module outer2 OuterC"
read_verilog replace_hier_mod7_alt.v
link_hier_module OuterC
replace_hier_module outer2 OuterC
report_modules
report_pins outer2
report_checks -through r3/D -fields input_pins

set verilog [make_result_file replace_hier_mod7_out.v]
write_verilog $verilog
report_file $verilog
exit_summary
