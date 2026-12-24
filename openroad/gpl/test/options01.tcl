# The global_placement flags and the uniform density command reach the
# placer. Placement quality is covered by nesterov_place_test.
source helpers.tcl
read_lef ./nangate45.lef
read_def ./gcd.def

set block [ord::get_db_block]
set input {}
foreach inst [$block getInsts] {
  lappend input $inst [$inst getLocation] [$inst getPlacementStatus]
}

proc restore_input { } {
  foreach { inst location status } $::input {
    $inst setLocation {*}$location
    $inst setPlacementStatus $status
  }
}

# Places from the input and returns the log.
proc place { args } {
  restore_input
  tee -quiet -variable log [list global_placement {*}$args]
  return $log
}

proc iterations { log } {
  regexp {Global placement finished at iteration (\d+)} $log -> count
  return $count
}

proc near { a b } {
  return [expr { abs($a - $b) < 0.001 }]
}

check "uniform density" {
  near [gpl::get_global_placement_uniform_density] 0.65
} 1
check "uniform density with padding" {
  near [gpl::get_global_placement_uniform_density -pad_left 1 -pad_right 1] 0.85
} 1

# A movable macro over about a third of the core. The density arithmetic is
# covered by placer_base_test.
set macro_master [odb::dbMaster_create [lindex [[ord::get_db] getLibs] 0] macro]
$macro_master setType BLOCK
$macro_master setWidth 40000
$macro_master setHeight 30000
$macro_master setFrozen
set macro [odb::dbInst_create $block $macro_master macro]
check "uniform density with a movable macro" {
  near [gpl::get_global_placement_uniform_density] 0.87
} 1
check "uniform density with the macro area in the denominator" {
  near [gpl::get_global_placement_uniform_density -macro_area_in_denominator] 0.95
} 1
odb::dbInst_destroy $macro

set log [place -skip_initial_place]
set default_iterations [iterations $log]
check "initial place skipped" {
  regexp {\[InitialPlace\]  Iter:} $log
} 0
check "default bin count" { regexp {Bin count \(X, Y\):\s+16\s*,\s*16} $log } 1

set log [place -skip_nesterov_place]
check "nesterov place skipped" {
  regexp {Global placement finished} $log
} 0
check "initial place runs" { regexp {\[InitialPlace\]  Iter:} $log } 1

set log [place -skip_initial_place -bin_grid_count 32]
check "bin count" { regexp {Bin count \(X, Y\):\s+32\s*,\s*32} $log } 1

set log [place -skip_initial_place -density uniform]
regexp {Placement target density:\s+([0-9.]+)} $log -> target
check "uniform target density" { expr { $target < 0.7 } } 1

set log [place -skip_initial_place -overflow 0.2]
check "looser overflow stops sooner" {
  expr { [iterations $log] < $default_iterations }
} 1

# A reference far below the design's HPWL slows the penalty ramp.
set log [place -skip_initial_place -reference_hpwl 100000]
check "low reference HPWL slows convergence" {
  expr { [iterations $log] > $default_iterations }
} 1

set log [place -skip_initial_place -max_phi_coef 1.2]
check "steeper penalty ramp converges sooner" {
  expr { [iterations $log] < $default_iterations }
} 1

set log [place -skip_initial_place -init_density_penalty 0.01]
check "higher initial penalty converges sooner" {
  expr { [iterations $log] < $default_iterations }
} 1

set log [place -incremental]
check "incremental placement runs" {
  expr { [regexp {GPL-0083} $log] && [regexp {Global placement finished} $log] }
} 1

# With -skip_io the IO pins are not placer pins.
set log [place]
regexp {Number of pins:\s+(\d+)} $log -> pins
set log [place -skip_io]
regexp {Number of pins:\s+(\d+)} $log -> pins_skip_io
check "skip_io drops the IO pins" {
  expr { $pins - $pins_skip_io }
} [llength [$block getBTerms]]
check "skip_io skips initial place" {
  regexp {\[InitialPlace\]  Iter:} $log
} 0

# The first routability step logs its congestion and target (GPL-0041).
proc first_pass { log } {
  set pattern {GPL-0041\] Routability step 1 at overflow [0-9.]+: weighted}
  append pattern { congestion ([0-9.]+)}
  append pattern { \(target ([0-9.]+)\)}
  if { ![regexp $pattern $log -> congestion target] } {
    return { -1 -1 }
  }
  return [list $congestion $target]
}

# Weighted congestion on gcd is about 0.3 from RUDY and 0.7 from the router.
lassign [first_pass [place -routability_driven -routability_target_rc_metric 0.5]] \
  congestion target
check "routability measures with RUDY" {
  expr { $congestion > 0 && $congestion < 0.5 }
} 1
check "routability target" { near $target 0.5 } 1
lassign [first_pass [place -routability_driven -routability_use_grt]] congestion
check "routability measures with the router" { expr { $congestion > 0.5 } } 1

# Cells inflate only in tiles above the minimum congestion for inflation.
set log [place -routability_driven -routability_target_rc_metric 0.1 \
  -routability_min_congestion_for_inflation 0.2 \
  -routability_max_inflation_total 0.02]
set inflation 0
regexp {GPL-0042\] Inflation \+([0-9.]+)} $log -> inflation
check "routability inflates cells" { expr { $inflation > 0 } } 1
check "inflation budget" { regexp {of the 2.00% budget} $log } 1

# A placement cluster stays with the placer, so this runs last. The cells on
# net _110_ are placed as one, sharing a center.
set cluster {}
foreach iterm [[$block findNet _110_] getITerms] {
  lappend cluster [[$iterm getInst] getName]
}
placement_cluster $cluster
place -skip_initial_place
set centers {}
foreach name $cluster {
  set box [[$block findInst $name] getBBox]
  lappend centers [list [expr { [$box xMin] + [$box xMax] }] \
    [expr { [$box yMin] + [$box yMax] }]]
}
check "placement cluster shares a center" { llength [lsort -unique $centers] } 1

exit_summary
