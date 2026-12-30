# A dbModNet stores its flat net.  A database written before that has no such
# net stored, and gets it from the pins when it is read.
#
# data/modnet_flat_net_old.odb is such a database and has to stay one, so it
# must not be written again.  Module "top" has the ports in, vdd_in, and out,
# and the instance u of module "sub", which has the ports a, en, and z and one
# cell on them.  The net vdd_in is a supply net.
source "helpers.tcl"

read_db "data/modnet_flat_net_old.odb"
set block [ord::get_db_block]

foreach mod_net [$block getModNets] {
  puts "dbModNet [$mod_net getHierarchicalName] has dbNet: [[$mod_net findRelatedNet] getName]"
}
foreach net [$block getNets] {
  $net checkSanityModNetConsistency
}
