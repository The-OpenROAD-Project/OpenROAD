# A value bit of a Liberty bus macro must connect to the same index it has in
# the instantiation, for both descending and ascending bus declarations.
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_liberty Nangate45/fakeram45_64x7.lib
read_lef Nangate45/fakeram45_64x7.lef
read_liberty macro_bus_order_cells.lib
read_lef macro_bus_order_cells.lef

proc find_inst { master_name } {
  set block [ord::get_db_block]
  foreach inst [$block getInsts] {
    if { [[$inst getMaster] getName] eq $master_name } {
      return $inst
    }
  }
  error "no instance of master $master_name"
}

proc check_conn { inst mterm expected_net } {
  set iterm [$inst findITerm $mterm]
  if { $iterm == "NULL" } {
    error "[$inst getName] has no pin $mterm"
  }
  set net [$iterm getNet]
  if { $net == "NULL" } {
    error "[$inst getName]/$mterm is unconnected"
  }
  set actual_net [$net getName]
  if { $actual_net ne $expected_net } {
    error "[$inst getName]/$mterm connects to $actual_net, not $expected_net"
  }
}

sv_elaborate --top top macro_bus_order.v
synthesize

set ram [find_inst fakeram45_64x7]
check_conn $ram clk clk
check_conn $ram ce_in ce
check_conn $ram we_in we
for { set i 0 } { $i < 6 } { incr i } {
  check_conn $ram "addr_in\[$i\]" "addr\[$i\]"
}
for { set i 0 } { $i < 7 } { incr i } {
  check_conn $ram "wd_in\[$i\]" "wdata\[$i\]"
  check_conn $ram "w_mask_in\[$i\]" "wmask\[$i\]"
  check_conn $ram "rd_out\[$i\]" "rdata\[$i\]"
}

sv_elaborate --top asc_top macro_bus_order.v
synthesize

set asc [find_inst asc_bus]
check_conn $asc clk clk
for { set i 0 } { $i < 3 } { incr i } {
  set pin [expr { 2 - $i }]
  check_conn $asc "a\[$pin\]" "a\[$i\]"
  check_conn $asc "y\[$pin\]" "y\[$i\]"
}

puts "pass"
