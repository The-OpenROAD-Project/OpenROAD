# diff_spef reads back the SPEF written for gcd: escaped SPEF names such as
# dpath\.a_lt_b\$in1\[0\] match db names such as dpath.a_lt_b$in1\[0\].
read_lef sky130hs/sky130hs.tlef
read_lef sky130hs/sky130hs_std_cell.lef
read_def gcd.def

# The writer keeps the unescaped brackets of this instance name.
[[ord::get_db_block] findInst _325_] rename {u_reg[3]}

set_extraction_rules_file ext_pattern.rules
extract_parasitics

# diff_spef logs the path it reads: write the SPEF in the working directory.
write_spef escaped_names.spef
diff_spef -file escaped_names.spef
