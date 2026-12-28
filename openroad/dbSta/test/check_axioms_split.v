// One net from the top module into two modules.
module sub (
    input a,
    output z
);
  BUF_X1 b1 (.A(a), .Z(z));
endmodule

module top (
    input in1,
    output out1,
    output out2
);
  wire w;
  BUF_X1 u0 (.A(in1), .Z(w));
  sub s1 (.a(w), .z(out1));
  sub s2 (.a(w), .z(out2));
endmodule
