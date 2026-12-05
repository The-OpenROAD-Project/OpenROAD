module top (in, clk, out);
  input in, clk;
  output out;
  wire n1, n2;
  DFF_X1 r1 (.D(in), .CK(clk), .Q(n1));
  BUF_X1 b1 (.A(n1), .Z(n2));
  DFF_X1 r2 (.D(n2), .CK(clk), .Q(out));
endmodule
