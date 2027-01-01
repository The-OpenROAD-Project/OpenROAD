# The consistency check of a dbNet warns when a dbModNet lists its pins in a
# different order than the dbNet.
#
# No call makes such a database, so this reads one written before the order
# was kept.  Revision 145 is the first that keeps it, and a database with that
# revision is not put in order when it is read, so the copy read here has its
# revision, the four bytes at offset 12, set to 145.
source "helpers.tcl"

set in [open "data/modnet_pin_order_old.odb" rb]
set contents [read $in]
close $in
set db_file [make_result_file "check_modnet_pin_order.odb"]
set out [open $db_file wb]
puts -nonewline $out [string replace $contents 12 15 [binary format i 145]]
close $out

read_db $db_file
[[ord::get_db_block] findNet "n"] checkSanityModNetConsistency
