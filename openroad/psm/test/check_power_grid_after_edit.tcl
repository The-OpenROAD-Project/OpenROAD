# Check that check_power_grid invalidates its cached result after swapMaster,
# placement status changes, instance destruction, obstructions, signal wires, and bpins
source helpers.tcl

read_lef check_power_grid_after_edit.lef
read_def check_power_grid_after_edit.def

set db [ord::get_db]
set block [ord::get_db_block]
set tech [$db getTech]
set m1 [$tech findLayer M1]
set m2 [$tech findLayer M2]
set u1 [$block findInst u1]
set u_unplaced [$block findInst u_unplaced]
$u_unplaced setLocation 2000 2000
$u_unplaced setPlacementStatus UNPLACED

# 1. Clean baseline
check_power_grid -net VDD

# 2. dbInst::swapMaster introduces and removes a short on VDD M2 stripe
$u1 swapMaster [$db findMaster INV_M2PIN]
catch { check_power_grid -net VDD } err
puts $err
$u1 swapMaster [$db findMaster INV_OK]
check_power_grid -net VDD

# 3. Placement status change to PLACED introduces a short; destroy removes it
$u_unplaced setPlacementStatus PLACED
catch { check_power_grid -net VDD } err
puts $err
odb::dbInst_destroy $u_unplaced
check_power_grid -net VDD

# 4. Routing obstruction creation introduces a short; destroy removes it
set obs [odb::dbObstruction_create $block $m1 6000 3900 7000 4100]
catch { check_power_grid -net VDD } err
puts $err
odb::dbObstruction_destroy $obs
check_power_grid -net VDD

# 5. Signal wire drawn over VDD M2 stripe introduces a short; detach/attach/destroy track it
set n1 [$block findNet n1]
set wire [odb::dbWire_create $n1]
set enc [odb::dbWireEncoder]
$enc begin $wire
$enc newPath $m2 ROUTED
$enc addPoint 2000 5000
$enc addPoint 3000 5000
$enc end
catch { check_power_grid -net VDD } err
puts $err
$wire detach
check_power_grid -net VDD
$wire attach $n1
catch { check_power_grid -net VDD } err
puts $err
odb::dbWire_destroy $wire
check_power_grid -net VDD

# 6. BPin placement status change to UNPLACED fails require_bterms; FIRM restores it
set vdd_bpin [lindex [[$block findBTerm VDD] getBPins] 0]
$vdd_bpin setPlacementStatus UNPLACED
catch { check_power_grid -net VDD } err
puts $err
$vdd_bpin setPlacementStatus FIRM
check_power_grid -net VDD

# 7. Unconnected POWER pin connecting to another POWER net (VDD2) invalidates VDD short check
set u1_vdd [$u1 findITerm VDD]
set vdd_net [$block findNet VDD]
$u1_vdd disconnect
check_power_grid -net VDD
set vdd2 [odb::dbNet_create $block VDD2]
$vdd2 setSigType POWER
$u1_vdd connect $vdd2
catch { check_power_grid -net VDD } err
puts $err
$u1_vdd disconnect
check_power_grid -net VDD
$u1_vdd connect $vdd_net
odb::dbNet_destroy $vdd2
