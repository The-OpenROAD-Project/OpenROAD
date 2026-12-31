top_dir=$(shell pwd)
data_dir=$(top_dir)/data

# Requires bin/openroad, bin/FasterCap, and data/process.<CORNER> files.

gen_pattern_bash=$(top_dir)/scripts/run_patterns.bash
gen_patterns=$(top_dir)/scripts/gen_patterns.bash
script_dir=$(top_dir)/scripts
openroad=$(top_dir)/bin/openroad

# gen_patterns args: run_dir openroad_exec process_file corner wire_cnt version(1=raw, 2=normalized)

5v2_min: 
	$(gen_patterns) $@ $(openroad) $(data_dir)/process.MIN MIN 5 2 ;  \
	echo " --- Wire Patterns Directory: $@"

5v2_typ: 
	$(gen_patterns) $@ $(openroad) $(data_dir)/process.TYP TYP 5 2 ; \
	echo " --- Wire Patterns Directory: $@"


run_fasterCap=$(top_dir)/scripts/run_fasterCap.bash
rcx2fasterCap=$(top_dir)/scripts/UniversalFormat2FasterCap_923.py
fasterCap=$(top_dir)/bin/FasterCap

5v2_typ_fasterCap:
	$(run_fasterCap) 5v2_typ $@ standard 20 ALL $(rcx2fasterCap) $(fasterCap)

5v2_min_fasterCap:
	$(run_fasterCap) 5v2_min $@ standard 20 ALL $(rcx2fasterCap) $(fasterCap)

parse_fasterCap_bash=$(top_dir)/scripts/parse_fasterCap.bash
fasterCapParsePython=$(top_dir)/scripts/fasterCapParse.py

5v2_typ_parse:
	$(parse_fasterCap_bash) $@  $(top_dir) 5v2_typ $(fasterCapParsePython) 3
	
5v2_min_parse:
	$(parse_fasterCap_bash) $@  $(top_dir) 5v2_min $(fasterCapParsePython) 3
	

readCaps_tcl=readCaps.rcx.tcl

model: 
	echo $@ ; \
        rm -rf $@ ; \
        mkdir $@ ; \
        cd $@ ; \
	echo "init_rcx_model -corner_names \"TYP MIN\" -met_cnt 7" > $(readCaps_tcl) ; \
	echo "read_rcx_tables -corner TYP -file  $(top_dir)/5v2_typ_parse/5v2_typ.caps " >>  $(readCaps_tcl) ; \
	echo "read_rcx_tables -corner TYP -file  $(top_dir)/5v2_typ/resistance.TYP " >>  $(readCaps_tcl) ; \
	echo "read_rcx_tables -corner TYP -file  $(top_dir)/5v2_min_patrse/5v2_typ.caps " >>  $(readCaps_tcl) ; \
	echo "read_rcx_tables -corner TYP -file  $(top_dir)/5v2_min/resistance.TYP " >>  $(readCaps_tcl) ; \
	echo "write_rcx_model -file 130.rcx.model " >> $(readCaps_tcl) ; \
	$(openroad) < $(readCaps_tcl) > OUT ; \
	# echo "$@ diffs: `diff -w -r . ../gen924.GOLD` "

