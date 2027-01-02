module unread (i);
  input i;
endmodule

module loop_chain (a, b, c, d, e, y, z, fb);
  input a;
  input b;
  input c;
  input d;
  input e;
  output y;
  output z;
  input fb;
  wire n1;
  wire n2;
  wire n3;
  wire n4;
  AND2_X1 g1 (.A1(a), .A2(b), .ZN(n1));
  AND2_X1 g2 (.A1(n1), .A2(c), .ZN(n2));
  AND2_X1 g3 (.A1(n2), .A2(d), .ZN(n3));
  AND2_X1 g4 (.A1(n3), .A2(e), .ZN(n4));
  AND2_X1 g5 (.A1(n4), .A2(a), .ZN(y));
  OR2_X1 g6 (.A1(fb), .A2(b), .ZN(z));
  unread s (.i(n1));
endmodule

module acd_resynth_hier_loop (clk, in, out);
  input clk;
  input [4:0] in;
  output out;
  wire [4:0] q;
  wire w;
  wire z;
  DFF_X1 r0 (.D(in[0]), .CK(clk), .Q(q[0]));
  DFF_X1 r1 (.D(in[1]), .CK(clk), .Q(q[1]));
  DFF_X1 r2 (.D(in[2]), .CK(clk), .Q(q[2]));
  DFF_X1 r3 (.D(in[3]), .CK(clk), .Q(q[3]));
  DFF_X1 r4 (.D(in[4]), .CK(clk), .Q(q[4]));
  loop_chain u1 (.a(q[0]), .b(q[1]), .c(q[2]), .d(q[3]), .e(q[4]), .y(w), .z(z), .fb(w));
  DFF_X1 r_out (.D(z), .CK(clk), .Q(out));
endmodule
