module leaf (a, b, c, d, y);
  input a;
  input b;
  input c;
  input d;
  output y;
  wire n1;
  wire n2;
  wire n3;
  AND2_X1 g1 (.A1(a), .A2(b), .ZN(n1));
  AND2_X1 g2 (.A1(n1), .A2(c), .ZN(n2));
  AND2_X1 g3 (.A1(n2), .A2(d), .ZN(n3));
  AND2_X1 g4 (.A1(n3), .A2(a), .ZN(y));
endmodule

module mid (clk, a, b, c, d, y);
  input clk;
  input a;
  input b;
  input c;
  input d;
  output y;
  wire leaf_y;
  wire n;
  wire q;
  wire n6;
  wire n7;
  wire n8;
  leaf u2 (.a(a), .b(b), .c(c), .d(d), .y(leaf_y));
  AND2_X1 g5 (.A1(leaf_y), .A2(d), .ZN(n));
  DFF_X1 r (.D(n), .CK(clk), .Q(q));
  AND2_X1 g6 (.A1(q), .A2(a), .ZN(n6));
  AND2_X1 g7 (.A1(n6), .A2(b), .ZN(n7));
  AND2_X1 g8 (.A1(n7), .A2(c), .ZN(n8));
  AND2_X1 g9 (.A1(n8), .A2(d), .ZN(y));
endmodule

module resynth_hier_nested (clk, in, out);
  input clk;
  input [3:0] in;
  output out;
  wire [3:0] q;
  wire y;
  DFF_X1 r0 (.D(in[0]), .CK(clk), .Q(q[0]));
  DFF_X1 r1 (.D(in[1]), .CK(clk), .Q(q[1]));
  DFF_X1 r2 (.D(in[2]), .CK(clk), .Q(q[2]));
  DFF_X1 r3 (.D(in[3]), .CK(clk), .Q(q[3]));
  mid u1 (.clk(clk), .a(q[0]), .b(q[1]), .c(q[2]), .d(q[3]), .y(y));
  DFF_X1 r_out (.D(y), .CK(clk), .Q(out));
endmodule
