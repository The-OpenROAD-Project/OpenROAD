# repair_timing -setup -pnr_aware on the starved-band design: every
# rebuffered cell must be on a row origin and the site grid, and declining
# must not remove them all. The congestion at each buffer is reported, not
# asserted against the ceiling: it is read after the whole pass, once other
# buffers may have been added to the same GCell.
source "pnr_aware_congestion_setup.tcl"

repair_timing -setup -pnr_aware

set_debug_level RSZ pnr_aware 0
report_worst_slack -max
rsz::report_pnr_siting

set block [ord::get_db_block]
set dbu [$block getDefUnits]

# Rebuffered cells only: the other moves site their cells differently.
set rebuffered {}
foreach inst [$block getInsts] {
  if { [dict exists $before [$inst getName]] } {
    continue
  }
  if { ![string match "rebuffer*" [$inst getName]] } {
    continue
  }
  lassign [$inst getLocation] x y
  dict set rebuffered [$inst getName] [list $x $y]
}

# Mean congestion over the GCells of the core.
set core [$block getCoreArea]
set core_sum 0.0
set core_count 0
foreach x_line $pnr::gcell_x {
  foreach y_line $pnr::gcell_y {
    set x [expr { $x_line + $pnr::tile / 2 }]
    set y [expr { $y_line + $pnr::tile / 2 }]
    if {
      $x < [$core xMin] || $x > [$core xMax] ||
      $y < [$core yMin] || $y > [$core yMax]
    } {
      continue
    }
    set core_sum [expr { $core_sum + [congestion $x $y] }]
    incr core_count
  }
}
set core_mean [expr { $core_sum / $core_count }]

set site_width [[[lindex [$block getRows] 0] getSite] getWidth]
set row_origins {}
foreach row [$block getRows] {
  dict set row_origins [[$row getBBox] yMin] 1
}

set sum 0.0
set illegal 0
foreach name [lsort -dictionary [dict keys $rebuffered]] {
  lassign [dict get $rebuffered $name] x y
  set here [congestion $x $y]
  set sum [expr { $sum + $here }]
  puts [format "%-10s at %7.2f %7.2f  congestion %.2f" \
    $name [expr { double($x) / $dbu }] [expr { double($y) / $dbu }] $here]
  if { ![dict exists $row_origins $y] } {
    puts "FAIL $name y=$y is not a row origin"
    incr illegal
  }
  if { $x % $site_width != 0 } {
    puts "FAIL $name x=$x is not site aligned"
    incr illegal
  }
}

set count [dict size $rebuffered]
set mean [expr { $count ? $sum / $count : 0 }]
puts [format "%d rebuffered cells: mean congestion %.2f against a core mean of\
  %.2f, %d illegal placements" $count $mean $core_mean $illegal]

if { $count == 0 } {
  puts "FAIL rebuffering placed nothing"
}
