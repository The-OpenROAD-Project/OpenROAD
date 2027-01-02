module const_and (fb, a, y, z);
  input fb;
  input a;
  output y;
  output z;
  wire zero;
  LOGIC0_X1 tie (.Z(zero));
  AND2_X1 g (.A1(a), .A2(zero), .ZN(y));
  AND2_X1 g2 (.A1(fb), .A2(zero), .ZN(z));
endmodule

module restructure_hier_const (clk, in, out);
  input clk;
  input in;
  output out;
  wire q;
  wire y;
  DFF_X1 r0 (.D(in), .CK(clk), .Q(q));
  const_and u1 (.fb(y), .a(q), .y(y), .z());
  DFF_X1 r1 (.D(y), .CK(clk), .Q(out));
endmodule
