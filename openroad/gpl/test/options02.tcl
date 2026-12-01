# The switches generated from PlaceOptions, their older aliases, unique
# prefixes and -options dicts give the same placement as the older switch
# names alone.
source helpers.tcl
read_lef ./nangate45.lef
read_def ./gcd.def

set block [ord::get_db_block]
set input {}
foreach inst [$block getInsts] {
  lappend input $inst [$inst getLocation] [$inst getPlacementStatus]
}

# Places from the input and returns the instance locations.
proc place { args } {
  foreach { inst location status } $::input {
    $inst setLocation {*}$location
    $inst setPlacementStatus $status
  }
  tee -quiet -variable log [list global_placement {*}$args]
  set locations {}
  foreach inst [$::block getInsts] {
    lappend locations [$inst getLocation]
  }
  return $locations
}

set input_locations {}
foreach { inst location status } $input {
  lappend input_locations $location
}
set reference [place -init_density_penalty 0.01 -skip_initial_place]
check "the placement moves the instances" {
  expr { $reference != $input_locations }
} 1

check "generated switches" {
  expr { [place -nesterov.init_density_penalty 0.01 -initial.max_iter 0] == $reference }
} 1

check "aliases, prefixes and generated switches mixed" {
  expr { [place -init_density_penalty 0.01 -initial.max_it 0] == $reference }
} 1

check "a later switch overrides an earlier one" {
  expr {
    [place -nesterov.init_density_penalty 0.5 -init_density_penalty 0.01 \
      -initial.max_iter 20 -skip_initial_place] == $reference
  }
} 1

set opts [default_options global_placement]
dict set opts initial.max_iter 0
check "-options dicts combine with the switches" {
  expr {
    [place -options {nesterov {init_density_penalty 0.5}} \
      -options $opts -nesterov.init_density_penalty 0.01] == $reference
  }
} 1

exit_summary
