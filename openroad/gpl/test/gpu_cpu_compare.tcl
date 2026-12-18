# Helpers for GPU tests that compare a GPU placement against a CPU placement
# of the same design, run from the same binary.
#
# gpuEnabled() is read once per process, so each backend runs in its own
# OpenROAD process. The test script re-runs itself with GPL_CHILD set, which
# makes it place the design and print "total hpwl:" without checking.

# Runs $script in a child OpenROAD process with ENABLE_GPU set to $enable_gpu
# and returns the total HPWL it prints.
proc gpl_child_total_hpwl { script enable_gpu } {
  set cmd [list env ENABLE_GPU=$enable_gpu GPL_CHILD=1 \
    $::env(OPENROAD_EXE) -no_init -no_splash -threads 1 -exit $script]
  # The child may write warnings to stderr; the HPWL line is what matters.
  set rc [catch { exec {*}$cmd 2>@1 } output]
  # A non-zero exit (crash, or failure after the HPWL line) must fail the test.
  if { $rc } {
    error "ENABLE_GPU=$enable_gpu run failed:\n$output"
  }
  if { ![regexp {total hpwl: ([0-9.eE+-]+)} $output -> hpwl] } {
    error "no total hpwl from ENABLE_GPU=$enable_gpu run:\n$output"
  }
  return $hpwl
}

# Checks the GPU placement against the CPU placement of the same design.
proc check_gpu_matches_cpu { script } {
  set cpu_hpwl [gpl_child_total_hpwl $script 0]
  set gpu_hpwl [gpl_child_total_hpwl $script 1]
  set rel_err [expr { abs($gpu_hpwl - $cpu_hpwl) / double($cpu_hpwl) }]
  puts "cpu total hpwl: $cpu_hpwl"
  puts "gpu total hpwl: $gpu_hpwl"
  puts "gpu vs cpu hpwl rel_err: $rel_err"
  # The GPU FFT differs from the CPU FFT by a small amount, about 0.1% here.
  # A bin-scale error gives about 1.9x, so 1% separates the two.
  check "GPU multi-region HPWL within 1% of CPU" \
    {expr {$rel_err < 0.01}} 1
}
