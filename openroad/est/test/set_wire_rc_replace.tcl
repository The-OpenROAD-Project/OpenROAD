# set_wire_rc -layer and -layers replace prior layers only after validation
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_liberty Nangate45/Nangate45_typ.lib
read_def reg3.def
source Nangate45/Nangate45.rc

# Mark a buffer-to-gate net as CLOCK so isNonLeafClock routes it to clk_layers.
[[ord::get_db_block] findNet u1z] setSigType CLOCK

# Distinct powers of 10 (kohm) identify the lowest layer in each via stack.
set_layer_rc -via via1 -resistance 1
set_layer_rc -via via2 -resistance 10
set_layer_rc -via via3 -resistance 100
set_layer_rc -via via4 -resistance 1000
set_layer_rc -via via5 -resistance 10000

set spef_file [make_result_file set_wire_rc_replace.spef]

proc pin_via_res { spef net_name pin_name } {
  estimate_parasitics -placement -spef_file $spef
  set stream [open $spef r]
  set in_net 0
  set in_res 0
  set found ""
  foreach line [split [read $stream] "\n"] {
    if { [string match "*D_NET *" $line] } {
      set in_net [expr { [lindex $line 1] eq $net_name }]
      set in_res 0
    } elseif { $in_net && $line eq "*RES" } {
      set in_res 1
    } elseif { $in_net && $line eq "*END" } {
      break
    } elseif { $in_res && [llength $line] == 4 } {
      lassign $line _ n1 n2 val
      if { $n1 eq $pin_name || $n2 eq $pin_name } {
        set found $val
        break
      }
    }
  }
  close $stream
  return [format %.0f $found]
}

set_wire_rc -signal -layer metal2
check "initial signal layer metal2" {
  pin_via_res $spef_file r1q r1:Q
} 1

set_wire_rc -signal -layer metal4
check "signal -layer replaces lower metal2 with metal4" {
  pin_via_res $spef_file r1q r1:Q
} 111

set_wire_rc -signal -layers {metal6 metal5}
check "signal -layers replaces metal4 with sorted lowest metal5" {
  pin_via_res $spef_file r1q r1:Q
} 1111

set_wire_rc -signal -resistance 1e-3 -capacitance 1e-1
check "explicit -resistance/-capacitance preserves signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

check_error "missing horizontal layer fails" {
  set_wire_rc -signal -layers {metal2 metal4}
} EST-0016
check "EST-0016 preserves prior signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

check_error "missing vertical layer fails" {
  set_wire_rc -signal -layers {metal3 metal5}
} EST-0017
check "EST-0017 preserves prior signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

check_error "unknown layer in -layers fails" {
  set_wire_rc -signal -layers {metal2 no_such_layer}
} EST-0002
check "EST-0002 preserves prior signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

check_error "unknown layer in -layer fails" {
  set_wire_rc -signal -layer no_such_layer
} EST-0015
check "EST-0015 preserves prior signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

check "extra positional arg with -layer fails" {
  catch { set_wire_rc -signal -layer metal2 extra }
} 1
check "extra positional arg with -layer preserves prior signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

check "extra positional arg with -layers fails" {
  catch { set_wire_rc -signal -layers {metal2 metal3} extra }
} 1
check "extra positional arg with -layers preserves prior signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

check_error "empty -layers fails" {
  set_wire_rc -signal -layers {}
} EST-0016
check "empty -layers preserves prior signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

set_wire_rc -clock -layer metal2
check "initial clock layer metal2" {
  pin_via_res $spef_file u1z u1:Z
} 1

set_wire_rc -clock -layer metal3
check "clock -layer replaces metal2 with metal3" {
  pin_via_res $spef_file u1z u1:Z
} 11
check "clock update preserves signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 1111

set_wire_rc -signal -layer metal2
set_wire_rc -layer metal4
check "untagged -layer replaces lower signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 111
check "untagged -layer replaces lower clock layers" {
  pin_via_res $spef_file u1z u1:Z
} 111

set_wire_rc -clock -layers {metal6 metal5}
check "clock -layers replaces metal4 with sorted lowest metal5" {
  pin_via_res $spef_file u1z u1:Z
} 1111
check "clock -layers preserves signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 111

set_wire_rc -signal -layer metal2
set_wire_rc -signal -layer metal3
check "signal update replaces signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 11
check "signal update preserves clock layers" {
  pin_via_res $spef_file u1z u1:Z
} 1111

read_lef -tech -tech_name tech2 Nangate45/Nangate45.lef
set_wire_rc -tech tech2 -signal -layer metal2
set_wire_rc -tech tech2 -clock -layer metal2
check "other tech update preserves default signal layers" {
  pin_via_res $spef_file r1q r1:Q
} 11
check "other tech update preserves default clock layers" {
  pin_via_res $spef_file u1z u1:Z
} 1111

set_wire_rc -tech Nangate45 -signal -layer metal2
set_wire_rc -tech Nangate45 -signal -layer metal4
check "tech-specific -layer replaces prior tech-specific layer" {
  pin_via_res $spef_file r1q r1:Q
} 111

exit_summary
