set fin_asap7_test_dir [file dirname [file normalize [info script]]]
set fin_asap7_platform_dir [file normalize [file join $fin_asap7_test_dir ../../../test]]
source [file join $fin_asap7_platform_dir asap7 asap7.vars]
read_lef [file join $fin_asap7_platform_dir $tech_lef]
foreach lef [concat [list $std_cell_lef] $extra_lef] {
  read_lef [file join $fin_asap7_platform_dir $lef]
}
unset fin_asap7_test_dir fin_asap7_platform_dir
