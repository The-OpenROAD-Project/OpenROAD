# Read the guides back from the database and write the routes made from
# them; see load_guides_threads.tcl.
set test_name load_guides_threads
source "helpers.tcl"

read_db [make_result_file "${test_name}.odb"]
set_routing_layers -signal met1-met5
if { ![grt::have_routes] } {
  error "The database has no guides."
}
write_global_route_segments \
  [make_result_file "${test_name}_[thread_count].segs"]
