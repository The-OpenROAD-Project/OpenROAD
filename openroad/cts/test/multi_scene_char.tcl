# TechChar characterizes using openSta_->cmdScene() and its scene-specific
# liberty cells rather than scenes().front() or the default liberty library,
# and does not cache auto-derived slew/cap bounds across scene switches.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_fast.lib
read_liberty Nangate45/Nangate45_slow.lib
define_scene fast -liberty Nangate45/Nangate45_fast.lib
define_scene slow -liberty Nangate45/Nangate45_slow.lib
read_lef Nangate45/Nangate45.lef
read_def "16sinks.def"

create_clock -period 5 clk
source Nangate45/Nangate45.rc
set_wire_rc -clock -layer metal3

set_debug_level CTS characterization 3

proc extract_char_table { log } {
  set lines {}
  set capturing 0
  foreach line [split $log "\n"] {
    if { [string match "minSegmentLength = *" $line] } {
      set capturing 1
    }
    if { $capturing } {
      if { [string match "idx <length,buffer>*" $line] } {
        break
      }
      lappend lines $line
    }
  }
  return [join $lines "\n"]
}

proc buffered_stats { table } {
  set max_cap_hdr 0
  set count 0
  set max_load 0
  set max_slew 0
  set max_delay 0
  foreach line [split $table "\n"] {
    if { [regexp {^maxCapacitance = (\d+)} $line -> v] } {
      set max_cap_hdr $v
    }
    if {
      [regexp {^\s*\d+\s+\d+\s+(\d+)\s+(\d+)\s+\S+\s+(\d+)\s+\d+\s+\d+\s+false\s+} \
        $line -> load slew delay]
    } {
      incr count
      if { $load > $max_load } {
        set max_load $load
      }
      if { $slew > $max_slew } {
        set max_slew $slew
      }
      if { $delay > $max_delay } {
        set max_delay $delay
      }
    }
  }
  return [list $max_cap_hdr $count $max_load $max_slew $max_delay]
}

# Characterize with fast as command scene (scenes().front()).
set_scene fast
set_cts_config -wire_unit 20 -root_buf CLKBUF_X3 -buf_list CLKBUF_X3
tee -quiet -variable log_fast { clock_tree_synthesis }
set table_fast [extract_char_table $log_fast]

# Characterize with slow as command scene (not scenes().front()).
set_scene slow
set_cts_config -wire_unit 20 -root_buf CLKBUF_X3 -buf_list CLKBUF_X3
tee -quiet -variable log_slow { clock_tree_synthesis }
set table_slow [extract_char_table $log_slow]

# Switching back to fast reproduces the fast characterization table exactly.
set_scene fast
set_cts_config -wire_unit 20 -root_buf CLKBUF_X3 -buf_list CLKBUF_X3
tee -quiet -variable log_fast_again { clock_tree_synthesis }
set table_fast_again [extract_char_table $log_fast_again]

lassign [buffered_stats $table_fast] fast_cap fast_count fast_load fast_slew fast_delay
lassign [buffered_stats $table_slow] slow_cap slow_count slow_load slow_slew slow_delay

check "fast characterization has buffered segments" \
  { expr { $fast_count > 0 } } 1
check "slow characterization has buffered segments" \
  { expr { $slow_count > 0 } } 1
check "slow scene retains buffered segments up to maxCapacitance" \
  { expr { $slow_cap > 0 && $slow_load == $slow_cap } } 1
check "slow scene buffered segment count matches full load range" \
  { expr { $slow_count == $fast_count } } 1
check "slow scene characterization differs from fast scene" \
  { expr { $table_slow ne $table_fast } } 1
check "slow scene max buffered delay exceeds fast scene" \
  { expr { $slow_delay > $fast_delay } } 1
check "switching back to fast scene reproduces fast characterization" \
  { expr { $table_fast_again eq $table_fast } } 1

exit_summary
