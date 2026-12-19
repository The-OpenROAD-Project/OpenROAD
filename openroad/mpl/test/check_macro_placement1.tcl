# Check macro placement feasibility command without clustering, annealing,
# report directory creation, or OpenDB mutations.
source "helpers.tcl"

# 1. Missing dbChip / dbBlock guard.
check_error "no block loaded" { check_macro_placement } MPL-0085

read_lef "./Nangate45/Nangate45.lef"
read_lef "./testcases/macro_only.lef"
read_def "./testcases/io_constraints1.def"

# Run in a clean scratch working directory so we can verify no report
# directory or output files are created by check_macro_placement.
set scratch_dir [make_result_test_dir "check_macro_placement1_cwd"]
set orig_cwd [pwd]
cd $scratch_dir

# Snapshot OpenDB state before check_macro_placement.
proc snapshot_db { } {
  set block [ord::get_db_block]
  set inst_state {}
  foreach inst [$block getInsts] {
    lappend inst_state [list \
      [$inst getName] \
      [$inst getLocation] \
      [$inst getOrient] \
      [$inst getPlacementStatus]]
  }
  return [list \
    $inst_state \
    [llength [$block getBlockages]] \
    [llength [$block getNets]] \
    [llength [$block getGroups]]]
}

set before_snapshot [snapshot_db]

# 2. Feasible design passes cleanly with no DB mutations and no output files.
check_macro_placement

set after_snapshot [snapshot_db]
check "OpenDB unchanged after check_macro_placement" \
  { string equal $before_snapshot $after_snapshot } 1
check "no report directory or output files created" \
  { llength [glob -nocomplain *] } 0

cd $orig_cwd

# 3. Argument validation checks.
check_error "-pin_aware_channels requires -min_channel_size" \
  { check_macro_placement -pin_aware_channels } MPL-0079
check_error "-min_channel_size wrong arity" \
  { check_macro_placement -min_channel_size {1 2 3} } MPL-0080

# 4. Global fence completely outside core area (MPL-0068).
check_error "global fence outside core" \
  { check_macro_placement -fence_lx 1000 -fence_ly 1000 -fence_ux 2000 -fence_uy 2000 } \
  MPL-0068

# 5. Macro + halo exceeds core dimensions (MPL-0006 + MPL-0048) and
#    virtual utilization exceeds floorplan area (MPL-0007 + MPL-0048).
with_output_to_variable halo_log {
  check_error "macro with halo too large for core" \
    { check_macro_placement -min_channel_size {60 60} } MPL-0048
}
check "MPL-0006 fired for oversized macro+halo" \
  { expr { [string first "MPL-0006" $halo_log] != -1 } } 1
check "MPL-0007 fired for virtual utilization > 1" \
  { expr { [string first "MPL-0007" $halo_log] != -1 } } 1

# Verify -min_channel_size on check_macro_placement did not mutate state for
# subsequent calls.
check_macro_placement

# 6. Fixed standard cell inside macro placement area (MPL-0050).
place_inst -cell DFF_X1 -name fixed_dff -orient R0 -status FIRM -loc "20 20"
check_error "fixed std cell in macro placement area" \
  { check_macro_placement } MPL-0050

# When all macros are fixed, check_macro_placement skips remaining checks
# cleanly just like rtl_macro_placer.
set macro [[ord::get_db_block] findInst MACRO_1]
$macro setPlacementStatus FIRM
check_macro_placement

# 7. Movable cells do not fit in macro placement area (MPL-0065 + MPL-0048).
$macro setPlacementStatus UNPLACED
set fixed_dff [[ord::get_db_block] findInst fixed_dff]
$fixed_dff setPlacementStatus UNPLACED
with_output_to_variable fit_log {
  check_error "movable cells don't fit in macro placement area" \
    { check_macro_placement -fence_lx 0 -fence_ly 0 -fence_ux 100 -fence_uy 100 } \
    MPL-0048
}
check "MPL-0065 fired for movable cells overflow" \
  { expr { [string first "MPL-0065" $fit_log] != -1 } } 1

exit_summary
