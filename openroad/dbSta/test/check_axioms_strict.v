// A two-level design for the check_axioms_strict test.
// It is consistent, and it has constructs that are legal but that the
// lint checks report: a net with no driver and an unused output port.
module sub (
    input a,
    output z,
    output unused
);
  wire nodrv;
  BUF_X1 b1 (.A(a), .Z(z));
  BUF_X1 b2 (.A(nodrv), .Z(unused));
endmodule

module top (
    input in1,
    output out1
);
  wire w;
  BUF_X1 u0 (.A(in1), .Z(w));
  sub s1 (.a(w), .z(out1), .unused());
endmodule
