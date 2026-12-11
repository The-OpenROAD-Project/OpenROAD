# Test place_pads placer mode on dense rows where most pads have no bump, or
# where every pad has a bump but the bumps are off the site grid
source "helpers.tcl"

# Init chip
read_lef Nangate45/Nangate45.lef
read_lef Nangate45_io/dummy_pads.lef

read_def Nangate45_blackparrot/floorplan.def

make_io_sites -horizontal_site IOSITE -vertical_site IOSITE -corner_site IOSITE -offset 15

# assign_io_bump creates a block terminal for each net
suppress_message PAD 33
suppress_message PAD 116

# Create count pads named <prefix>_<i>, each on its own net. Every stride-th
# pad gets the next of the first bumps bumps in the one-row array <prefix>_.
proc make_pads { prefix count stride bumps } {
  set block [ord::get_db_block]
  set master [[ord::get_db] findMaster PADCELL_SIG_V]
  set pads {}
  for { set i 0 } { $i < $count } { incr i } {
    set inst [odb::dbInst_create $block $master "${prefix}_$i"]
    set net [odb::dbNet_create $block "${prefix}_net_$i"]
    [$inst findITerm PAD] connect $net
    lappend pads "${prefix}_$i"
    if { $i % $stride == 0 && $i / $stride < $bumps } {
      assign_io_bump -net "${prefix}_net_$i" "${prefix}_[expr { $i / $stride }]_0"
    }
  }
  return $pads
}

# 106 pads fill 2650um of the 2690um row. One in four of the first 65 pads
# has a bump, and the rest have none.
make_io_bump_array -bump DUMMY_BUMP -origin "210 215" -pitch "160 160" \
  -rows 1 -columns 17 -prefix south_
place_pads -mode placer -row IO_SOUTH {*}[make_pads south 106 4 17]

# Every pad has a bump, at a pitch off the 1um site grid
make_io_bump_array -bump DUMMY_BUMP -origin "145 2740" -pitch "25.4 25.4" \
  -rows 1 -columns 60 -prefix north_
place_pads -mode placer -row IO_NORTH {*}[make_pads north 60 1 60]

set def_file [make_result_file "place_pads_placer_unbumped.def"]
write_def $def_file
diff_files $def_file "place_pads_placer_unbumped.defok"
