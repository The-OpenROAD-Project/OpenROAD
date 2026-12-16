// rx reads the register r1 and ry reads the gate g4; nothing reads rx or ry.
// A register that crossed h1 or g4 would leave its reader one register
// early, so r1 and r3 stay.  The third cone (r5) still retimes.
module top (a, b, c, rst_n, clk, y, z, w);
  input a;
  input b;
  input c;
  input rst_n;
  input clk;
  output y;
  output z;
  output w;
  wire d1, q1, n1, n2, n3, n4, n5, d2, q2;
  wire d3, q3, m0, m1, m2, m3, m4, m5, d4, q4;
  wire d5, q5, p1, p2, p3, p4, p5, d6, q6;

  AND2_X1 g0 (.A1(a), .A2(rst_n), .ZN(d1));
  DFF_X1 r1 (.D(d1), .CK(clk), .Q(q1));
  DFF_X1 rx (.D(q1), .CK(clk));
  INV_X1 h1 (.A(q1), .ZN(n1));
  INV_X1 h2 (.A(n1), .ZN(n2));
  INV_X1 h3 (.A(n2), .ZN(n3));
  INV_X1 h4 (.A(n3), .ZN(n4));
  INV_X1 h5 (.A(n4), .ZN(n5));
  AND2_X1 g1 (.A1(n5), .A2(rst_n), .ZN(d2));
  DFF_X1 r2 (.D(d2), .CK(clk), .Q(q2));
  BUF_X1 g2 (.A(q2), .Z(y));

  AND2_X1 g3 (.A1(b), .A2(rst_n), .ZN(d3));
  DFF_X1 r3 (.D(d3), .CK(clk), .Q(q3));
  INV_X1 g4 (.A(q3), .ZN(m0));
  DFF_X1 ry (.D(m0), .CK(clk));
  INV_X1 k1 (.A(m0), .ZN(m1));
  INV_X1 k2 (.A(m1), .ZN(m2));
  INV_X1 k3 (.A(m2), .ZN(m3));
  INV_X1 k4 (.A(m3), .ZN(m4));
  INV_X1 k5 (.A(m4), .ZN(m5));
  AND2_X1 g5 (.A1(m5), .A2(rst_n), .ZN(d4));
  DFF_X1 r4 (.D(d4), .CK(clk), .Q(q4));
  BUF_X1 g6 (.A(q4), .Z(z));

  AND2_X1 g7 (.A1(c), .A2(rst_n), .ZN(d5));
  DFF_X1 r5 (.D(d5), .CK(clk), .Q(q5));
  INV_X1 j1 (.A(q5), .ZN(p1));
  INV_X1 j2 (.A(p1), .ZN(p2));
  INV_X1 j3 (.A(p2), .ZN(p3));
  INV_X1 j4 (.A(p3), .ZN(p4));
  INV_X1 j5 (.A(p4), .ZN(p5));
  AND2_X1 g8 (.A1(p5), .A2(rst_n), .ZN(d6));
  DFF_X1 r6 (.D(d6), .CK(clk), .Q(q6));
  BUF_X1 g9 (.A(q6), .Z(w));
endmodule
