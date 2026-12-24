// A two-level design for the repair_antennas_hier_names test.  It already has
// two diodes, as a design repaired earlier and read back does: ANTENNA_1
// inside the module instance u1 and ANTENNA_2 in the top module.  The loads
// of the long nets n1 and n2 are in the top module.
module sub (
    input a,
    output z
);
  sky130_fd_sc_hs__diode_2 ANTENNA_1 (.DIODE(a));
  sky130_fd_sc_hs__buf_1 buf1 (.A(a), .X(z));
endmodule

module top (
    input in1,
    input in2,
    input in3,
    output out1,
    output out2,
    output out3
);
  wire n1;
  wire n2;
  sky130_fd_sc_hs__buf_1 drvr1 (.A(in1), .X(n1));
  sky130_fd_sc_hs__buf_1 load1 (.A(n1), .X(out1));
  sky130_fd_sc_hs__buf_1 drvr2 (.A(in2), .X(n2));
  sky130_fd_sc_hs__buf_1 load2 (.A(n2), .X(out2));
  sky130_fd_sc_hs__diode_2 ANTENNA_2 (.DIODE(in3));
  sub u1 (.a(in3), .z(out3));
endmodule
