# A SKY130 pad in issue #10256 uses three-vertex POLYGONs as macro OBS.
source "helpers.tcl"
read_lef "sky130hd/sky130hd.tlef"
read_lef "lef_obs45_triangle.lef"

set master [[ord::get_db] findMaster obs45]
set layers {}
foreach poly [$master getPolygonObstructions] {
  lappend layers [[$poly getTechLayer] getName]
}
if { "met2" ni $layers } {
  error "Manhattan control missing from macro OBS"
}
if { [lsort $layers] ne {met1 met2} } {
  error "Expected one met1 triangle and one met2 control; got layers: $layers"
}

# Count alone can't distinguish the triangle from its enclosing rectangle.
# Inspect the emitted vertices without depending on winding or starting point.
set out [make_result_file "obs45_written.lef"]
if { ![odb::write_lef [$master getLib] $out] } {
  error "Could not export the obs45 library"
}
set f [open $out r]
set layer ""
set met1_polygons {}
while { [gets $f line] >= 0 } {
  if { [regexp {^\s*LAYER\s+(\w+)} $line -> name] } {
    set layer $name
  } elseif { $layer eq "met1" && [regexp {^\s*POLYGON\s+([^;]+);} $line -> coords] } {
    set points {}
    foreach {x y} $coords {
      lappend points [list [expr { double($x) }] [expr { double($y) }]]
    }
    lappend met1_polygons [lsort -dictionary $points]
  }
}
close $f
set triangle [lsort -dictionary {{2.0 8.0} {8.0 2.0} {2.0 2.0}}]
if { $met1_polygons ne [list $triangle] } {
  error "Expected exactly one met1 polygon with vertices $triangle; got: $met1_polygons"
}
puts "pass"
