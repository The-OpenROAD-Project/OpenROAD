# Read the guides back from the database and write the routes made from
# them; see load_guides_threads.tcl.
set test_name load_guides_threads
source "helpers.tcl"

read_db [make_result_file "${test_name}.odb"]
set_routing_layers -signal met1-met5
if { ![grt::have_routes] } {
  error "The database has no guides."
}
# One name whatever the thread count: OpenROAD caps -threads at the
# hardware's count, so the count asked for is not the count used.
write_global_route_segments [make_result_file "${test_name}.segs"]
