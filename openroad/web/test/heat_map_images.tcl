# save_image -web keeps a heat map current: after the placement changes, the
# next image shows the new density, whether the heat map is on for the image
# alone or in the shared display controls.
source "helpers.tcl"

proc read_file_bytes { path } {
  set f [open $path rb]
  set data [read $f]
  close $f
  return $data
}

# The bytes of save_image -web with `args`, without the instances and the
# layers: what changes is the heat map's.
proc image { name args } {
  set path [make_result_file heat_map_images_$name.png]
  save_image -web -width 200 -display_option {Instances/* false} \
    -display_option {Layers/* false} {*}$args $path
  return [read_file_bytes $path]
}

# Moves every instance a quarter of the way to the core's left edge, then
# legalizes, without the filler cells.
proc squeeze_left { } {
  remove_fillers
  set block [ord::get_db_block]
  set x0 [[$block getCoreArea] xMin]
  foreach inst [$block getInsts] {
    if { [$inst isFixed] } {
      continue
    }
    set location [$inst getLocation]
    set x [lindex $location 0]
    $inst setLocation [expr { $x0 + ($x - $x0) * 3 / 4 }] [lindex $location 1]
  }
  detailed_placement
}

read_lef Nangate45/Nangate45.lef
read_def gcd_nangate45.def

set plain [image plain]
set density_option {{Heat Maps/Placement Density} true}
foreach mode { image shared } {
  if { $mode eq "image" } {
    set options [list -display_option $density_option]
  } else {
    gui::set_display_controls "Heat Maps/Placement Density" visible true
    set options {}
  }
  set before [image ${mode}_before {*}$options]
  check "$mode: the heat map is drawn" { expr { $before ne $plain } } 1
  check "$mode: the same placement has the same density" {
    expr { [image ${mode}_again {*}$options] eq $before }
  } 1

  squeeze_left
  check "$mode: the density follows the new placement" {
    expr { [image ${mode}_moved {*}$options] ne $before }
  } 1
}

exit_summary
