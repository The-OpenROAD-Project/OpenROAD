# A pin_access or detailed_route that fails in pin access, with the error
# caught, must not leave partial pin access data behind for
# global_route -end_incremental to update.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_lef blocked_pin.lef
read_def gcd.def

set block [ord::get_db_block]
set master [[ord::get_db] findMaster BLOCKED_PIN_X1]
set inst [odb::dbInst_create $block $master blocked]
$inst setLocation 60420 112000
$inst setOrient MX
$inst setPlacementStatus PLACED
[$inst findITerm A] connect [$block findNet _000_]

catch { pin_access -verbose 0 } err
puts "pin_access: $err"

global_route

global_route -start_incremental
[$block findInst _762_] setLocation 60800 109200
global_route -end_incremental

catch { detailed_route -verbose 0 } err
puts "detailed_route: $err"

global_route -start_incremental
[$block findInst _762_] setLocation 60420 109200
global_route -end_incremental
