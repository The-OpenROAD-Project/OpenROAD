# A register that nothing reads has no edge in the retiming graph, so the
# chain that ends in it is fenced: rx reads the register r1 and ry reads the
# gate g4.  r1 does not cross h1 and r3 does not cross g4 (3 fenced
# registers; the same cone without a reader, that of r5, takes 5 slides),
# and rx and ry read what they read before.
source "helpers.tcl"
source "ret_report.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog retime_unread_register.v
link_design top
create_clock -period 0.15 clk

retime
report_kept {r1 r3 r5}
report_reads {rx/D ry/D g4/A}
