# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

if { ![gui::enabled] } {
  puts stderr "ERROR: gui::enabled returned false"
  exit 1
}

set marker [open "/tmp/openroad-gui-smoke.marker" "w"]
puts $marker "ok"
close $marker
exit 0
