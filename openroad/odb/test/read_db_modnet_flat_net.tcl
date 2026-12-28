# A dbModNet stores its flat net.  A database written before that has no such
# net stored, and gets it from the pins when it is read.
#
# data/modnet_pin_order_old.odb is such a database and has to stay one, so it
# must not be written again.
source "helpers.tcl"

read_db "data/modnet_pin_order_old.odb"
set block [ord::get_db_block]

set net [$block findNet "n"]
set mod_net [[$block getTopModule] getModNet "n"]
puts "dbModNet n has dbNet: [[$mod_net findRelatedNet] getName]"
$net checkSanityModNetConsistency
