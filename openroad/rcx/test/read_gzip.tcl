# Gzipped rules extract the same parasitics as plain ones, whatever their path,
# and a gzipped file that is missing or cut short is an error.
source helpers.tcl

proc gzip_file { from to } {
  set in [open $from rb]
  set out [open $to wb]
  puts -nonewline $out [zlib gzip [read $in]]
  close $in
  close $out
}

# The parasitics extracted with rules_file, without the SPEF's date and version.
proc extract_with { rules_file name } {
  set_extraction_rules_file $rules_file
  extract_parasitics -max_res 0 -coupling_threshold 0.1
  set spef_file [make_result_file $name.spef]
  write_spef $spef_file
  set in [open $spef_file]
  set spef [read $in]
  close $in
  return [regsub -all -line {^\*(DATE|VERSION).*$} $spef ""]
}

proc check { what condition } {
  if { !$condition } {
    error $what
  }
}

read_lef sky130hs/sky130hs.tlef
read_lef sky130hs/sky130hs_std_cell.lef
read_liberty sky130hs/sky130hs_tt.lib
read_def gcd.def

set rules ext_pattern.rules
set plain [extract_with $rules read_gzip_plain]
check "no parasitics extracted" [string match "*\\*D_NET*" $plain]

set gz [make_result_file read_gzip.rules.gz]
gzip_file $rules $gz
check "gzipped rules extract other parasitics" \
  [string equal $plain [extract_with $gz read_gzip_gz]]

set dir "[make_result_file read_gzip] dir"
for { set i 0 } { $i < 6 } { incr i } {
  append dir "/" [string repeat d 100]
}
file mkdir $dir
set far $dir/read_gzip.rules.gz
gzip_file $rules $far
check "rules at a long path with a space extract other parasitics" \
  [string equal $plain [extract_with $far read_gzip_far]]

set far_plain $dir/read_gzip.rules
file copy -force $rules $far_plain
check "plain rules at a long path extract other parasitics" \
  [string equal $plain [extract_with $far_plain read_gzip_far_plain]]

set missing [make_result_file read_gzip_missing.spef.gz]
file delete $missing
check "missing SPEF accepted" [catch { diff_spef -file $missing }]

set in [open $gz rb]
set data [read $in]
close $in
set cut [make_result_file read_gzip_cut.rules.gz]
set out [open $cut wb]
puts -nonewline $out [string range $data 0 [expr { [string length $data] / 2 }]]
close $out
check "rules cut short accepted" [catch { extract_with $cut read_gzip_cut }]

puts "pass"
