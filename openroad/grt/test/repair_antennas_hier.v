// A two-level design for the repair_antennas_hier test.  The loads of the
// long net n1 are inside the module instance u1.
module sub (
    input a,
    output z
);
  wire w;
  sky130_fd_sc_hs__buf_1 load1 (.A(a), .X(w));
  sky130_fd_sc_hs__buf_1 load2 (.A(w), .X(z));
endmodule

module top (
    input in1,
    output out1
);
  wire n1;
  sky130_fd_sc_hs__buf_1 drvr (.A(in1), .X(n1));
  sub u1 (.a(n1), .z(out1));
endmodule
