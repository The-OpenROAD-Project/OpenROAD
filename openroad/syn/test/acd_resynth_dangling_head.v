module top(clk, a, b, c, d, y, co_q);
  input clk, a, b, c, d;
  output y, co_q;
  wire qa, qb, qc, qd, s, co, t1, t2, t3, t4;
  DFF_X1 ra (.D(a), .CK(clk), .Q(qa));
  DFF_X1 rb (.D(b), .CK(clk), .Q(qb));
  DFF_X1 rc (.D(c), .CK(clk), .Q(qc));
  DFF_X1 rd (.D(d), .CK(clk), .Q(qd));
  HA_X1 ha (.A(qa), .B(qb), .S(s), .CO(co));
  XOR2_X1 x1 (.A(s), .B(qc), .Z(t1));
  INV_X1 i1 (.A(t1), .ZN(t2));
  INV_X1 i2 (.A(t2), .ZN(t3));
  NAND2_X1 n1 (.A1(t3), .A2(qd), .ZN(t4));
  DFF_X1 ry (.D(t4), .CK(clk), .Q(y));
  DFF_X1 rco (.D(co), .CK(clk), .Q(co_q));
endmodule
