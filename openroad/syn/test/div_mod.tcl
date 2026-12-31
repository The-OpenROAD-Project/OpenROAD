# Division and modulo must be lowered and exported with driven outputs.
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef

proc check_outputs_driven {} {
  set block [ord::get_db_block]
  foreach port {y r} {
    for {set i 0} {$i < 8} {incr i} {
      set name [format {%s[%d]} $port $i]
      set net [$block findNet $name]
      if {$net eq "NULL" || $net eq ""} {
        error "missing output net $name"
      }
      if {[llength [$net getITerms]] == 0} {
        error "output net $name has no driver"
      }
    }
  }
}

sv_elaborate --std=1364-2005 --top div_mod div_mod.v
synthesize
check_outputs_driven
set insts [llength [[ord::get_db_block] getInsts]]
if {$insts == 0} {
  error "no instances after synthesizing unsigned div/mod"
}
puts "unsigned div/mod instances: $insts"
write_verilog div_mod_unsigned_out.v

sv_elaborate --std=1364-2005 --top div_mod_signed div_mod.v
synthesize -reduce_name_loss
check_outputs_driven
set insts [llength [[ord::get_db_block] getInsts]]
if {$insts == 0} {
  error "no instances after synthesizing signed div/mod"
}
puts "signed div/mod instances: $insts"
write_verilog div_mod_signed_out.v
