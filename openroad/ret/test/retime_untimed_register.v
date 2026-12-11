// The chain of retime_basic (r1, four inverters, r2) next to a chain of three
// registers (rx, ry, rz) that the test takes out of timing.
module top (a, b, c, clk, y, z);
  input a;
  input b;
  input c;
  input clk;
  output y;
  output z;
  wire n0, q1, n1, n2, n3, n4, q2;
  wire m0, qx, m1, qy, m2, qz;

  AND2_X1 g0 (.A1(a), .A2(b), .ZN(n0));
  DFF_X1 r1 (.D(n0), .CK(clk), .Q(q1));
  INV_X1 g1 (.A(q1), .ZN(n1));
  INV_X1 g2 (.A(n1), .ZN(n2));
  INV_X1 g3 (.A(n2), .ZN(n3));
  INV_X1 g4 (.A(n3), .ZN(n4));
  DFF_X1 r2 (.D(n4), .CK(clk), .Q(q2));
  BUF_X1 g5 (.A(q2), .Z(y));

  AND2_X1 h0 (.A1(a), .A2(c), .ZN(m0));
  DFF_X1 rx (.D(m0), .CK(clk), .Q(qx));
  BUF_X1 h1 (.A(qx), .Z(m1));
  DFF_X1 ry (.D(m1), .CK(clk), .Q(qy));
  BUF_X1 h2 (.A(qy), .Z(m2));
  DFF_X1 rz (.D(m2), .CK(clk), .Q(qz));
  BUF_X1 h3 (.A(qz), .Z(z));
endmodule
