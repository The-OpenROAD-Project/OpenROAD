# Regression for the pre-kSchemaStoreAreaAsInt64 area migration at dbu=8000.
# area_migration_dbu8000.odb is a schema-98 database at dbu_per_micron=8000
# (a value lefin accepts) whose metal1 layer carries a 1.0 um^2 MINIMUMAREA.
# 8000 does not divide the faux migration scale, so before the fix the integer
# de-scale in dbDatabase.cpp read the area back ~4.167% too large.
source "helpers.tcl"

set db [ord::get_db]
read_db "area_migration_dbu8000.odb"

set dbu [$db getDbuPerMicron]
set want [expr { $dbu * $dbu }] ;# internal units for 1.0 um^2
set layer [[lindex [$db getTechs] 0] findLayer metal1]
set got [$layer getArea]
if { $got != $want } {
  puts "FAIL: metal1 MINIMUMAREA read back as $got, expected $want (dbu=$dbu)"
  exit 1
}
puts "pass"
exit 0
