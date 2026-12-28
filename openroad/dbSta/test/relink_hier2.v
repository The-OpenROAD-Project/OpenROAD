module sub (input a, output z);
  wire v1;
  BUF_X1 b1 (.A(a), .Z(v1));
  BUF_X1 b3 (.A(v1), .Z(z));
endmodule

module top (input in1, output out1);
  wire m1;
  wire m2;
  BUF_X1 u1 (.A(in1), .Z(m1));
  sub s1 (.a(m1), .z(m2));
  BUF_X1 u3 (.A(m2), .Z(out1));
endmodule
