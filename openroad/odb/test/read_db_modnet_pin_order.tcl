# A dbModNet lists its pins in the order of the dbNet.  A database written
# before that was kept is put in order when it is read.
#
# data/modnet_pin_order_old.odb is such a database and has to stay one, so it
# must not be written again.  Its dbModNet "n" lists the pins as
# i1/a i3/a i2/a i0/a.
source "helpers.tcl"

read_db "data/modnet_pin_order_old.odb"
set block [ord::get_db_block]

proc pin_names { net } {
  set names {}
  foreach pin [$net getITerms] {
    lappend names [$pin getName]
  }
  return $names
}

puts "dbNet:    [pin_names [$block findNet "n"]]"
puts "dbModNet: [pin_names [[$block getTopModule] getModNet "n"]]"
