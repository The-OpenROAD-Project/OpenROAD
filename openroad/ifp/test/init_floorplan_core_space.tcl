# init_floorplan/make_rows -core_space value checks
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_liberty Nangate45/Nangate45_typ.lib
read_verilog reg1.v
link_design top

set site FreePDK45_38x28_10R_NP_162NW_34O

# Braced or quoted margins (as from a Makefile variable), a non-numeric
# margin, a negative margin, and the wrong number of margins.
set bad_core_spaces [list {{1 2 10 20}} {"1 2 10 20"} {1 2 x 4} {-1 2 3 4} {1 2 3}]

foreach core_space $bad_core_spaces {
  catch {
    initialize_floorplan -utilization 30 -core_space $core_space -site $site
  }
}

# Margins in the order bottom, top, left, right.
initialize_floorplan -utilization 30 -core_space {1 2 10 20} -site $site

foreach core_space $bad_core_spaces {
  catch { make_rows -core_space $core_space -site $site }
}
