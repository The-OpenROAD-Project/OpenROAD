module sub (input a, output z);
  wire w1;
  wire w2;
  BUF_X1 b1 (.A(a), .Z(w1));
  BUF_X1 b2 (.A(w1), .Z(w2));
  BUF_X1 b3 (.A(w2), .Z(z));
endmodule

module top (input in1, output out1);
  wire n1;
  wire n2;
  wire n3;
  BUF_X1 u1 (.A(in1), .Z(n1));
  sub s1 (.a(n1), .z(n2));
  BUF_X1 u2 (.A(n2), .Z(n3));
  BUF_X1 u3 (.A(n3), .Z(out1));
endmodule
