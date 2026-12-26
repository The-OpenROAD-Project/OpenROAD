# In save_image -web and in save_animated_gif, each -display_option key reaches
# the web renderer as itself, whatever characters it holds, and each value is
# read as a Tcl boolean.
source "helpers.tcl"

proc read_file_bytes { path } {
  set f [open $path rb]
  set data [read $f]
  close $f
  return $data
}

# The bytes of the PNG save_image -web writes with `args`.
proc image { name args } {
  set path [make_result_file display_option_keys_$name.png]
  save_image -web -width 200 {*}$args $path
  return [read_file_bytes $path]
}

# The bytes of a one-frame GIF save_animated_gif writes with `args`.
proc gif { name args } {
  set path [make_result_file display_option_keys_$name.gif]
  set key [save_animated_gif -start $path]
  try {
    save_animated_gif -add -key $key -width 200 {*}$args
  } finally {
    save_animated_gif -end -key $key
  }
  return [read_file_bytes $path]
}

read_lef Nangate45/Nangate45.lef
read_def gcd_nangate45.def

# Characters outside ASCII, from the 2-byte and the 4-byte UTF-8 ranges.
set wide "[format %c 0xe9][format %c 0x1f600]"

set odd_keys [list \
  quote {a"b} \
  backslash "a\\" \
  newline "a\nb" \
  tab "a\tb" \
  unit_separator "a\u001fb" \
  surrogate "a\ud800b" \
  non_ascii "a${wide}b"]

foreach render { image gif } {
  set plain [$render plain]
  set no_cells [$render no_cells -display_option {stdcells false}]
  check "$render: stdcells false changes the image" {
    expr { $plain ne $no_cells }
  } 1

  # A heat map is a renderer's control, drawn for this image only.
  set density [$render density \
    -display_option {{Heat Maps/Placement Density} true}]
  check "$render: a heat map changes the image" {
    expr { $plain ne $density }
  } 1
  check "$render: the heat map does not stick" {
    expr { [$render plain_again] eq $plain }
  } 1

  # The whole key names no option, rather than setting stdcells.
  check_error "$render: a quote in a key sets no other option" {
    $render injected -display_option {{stdcells":false,"x} true}
  } WEB-0143

  # An odd key names no option.
  foreach { label key } $odd_keys {
    check_error "$render: a $label in a key names no option" {
      $render $label -display_option [list $key true] \
        -display_option {stdcells false}
    } WEB-0143
  }

  # visible_layers is no on/off option.
  check_error "$render: visible_layers is no display option" {
    $render wrong_type -display_option {visible_layers true} \
      -display_option {stdcells false}
  } WEB-0143

  # Values read as Qt reads them; the later of two settings wins.
  set off [$render off -display_option {stdcells off}]
  check "$render: off is false" { expr { $off eq $no_cells } } 1
  set yes [$render yes -display_option {stdcells off} \
    -display_option {stdcells yes}]
  check "$render: yes is true" { expr { $yes eq $plain } } 1
  check_error "$render: a value that is no boolean" {
    $render typo -display_option {stdcells typo}
  } WEB-0139
}

exit_summary
