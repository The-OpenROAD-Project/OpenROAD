set fin_test_dir [file dirname [file normalize [info script]]]
source [file join $fin_test_dir helpers.tcl]
source [file join $fin_test_dir asap7_read_lefs.tcl]
set test_name aes_cipher_top_asap7_lp_fill_min_fill

read_def [file join $fin_test_dir aes_cipher_top_asap7_prefill.def]
set start [clock milliseconds]
lp_fill -rules [file join $fin_test_dir asap7_fill.json] \
  -objective min_fill -solver pdlp -solver_threads 16 -num_threads 16 \
  -window_size 25 -resolution 4 \
  -min_density 0.20 -max_density 0.70
puts [format "Runtime: %.3f s" [expr { ([clock milliseconds] - $start) / 1000.0 }]]

set def_file [make_result_file $test_name.def]
write_def $def_file
