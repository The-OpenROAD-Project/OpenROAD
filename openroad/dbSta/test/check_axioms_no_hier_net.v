// A net inside the top module, n1, and a net into a module, w.
module sub (
    input a,
    output z
);
  BUF_X1 b1 (.A(a), .Z(z));
endmodule

module top (
    input in1,
    input in2,
    output out1,
    output out2
);
  wire w;
  wire n1;
  BUF_X1 u0 (.A(in1), .Z(w));
  sub s1 (.a(w), .z(out1));
  BUF_X1 u1 (.A(in2), .Z(n1));
  BUF_X1 u2 (.A(n1), .Z(out2));
endmodule
