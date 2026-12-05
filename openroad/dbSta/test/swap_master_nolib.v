module top (in, clk, out, out2);
  input in, clk;
  output out, out2;
  wire n1, n2, n4, n5;
  DFF_X1 r1 (.D(in), .CK(clk), .Q(n1));
  BUF_X1 b1 (.A(n1), .Z(n2));
  DFF_X1 r2 (.D(n2), .CK(clk), .Q(out));
  DFF_X1 r3 (.D(in), .CK(clk), .Q(n4));
  BUF_X1_NOLIB b3 (.A(n4), .Z(n5));
  DFF_X1 r4 (.D(n5), .CK(clk), .Q(out2));
endmodule
