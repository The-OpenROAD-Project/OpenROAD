module top(clk, a, b, c, y);
  input clk, a, b, c;
  output y;
  wire qa, qb, qc, pa, t1, t2, t3;
  DFF_X1 ra (.D(a), .CK(clk), .Q(qa));
  DFF_X1 rb (.D(b), .CK(clk), .Q(qb));
  DFF_X1 rc (.D(c), .CK(clk), .Q(qc));
  POWER_AND p1 (.A(qa), .Y(pa));
  OR2_X1 o1 (.A1(pa), .A2(qb), .ZN(t1));
  INV_X1 i1 (.A(t1), .ZN(t2));
  NAND2_X1 n1 (.A1(t2), .A2(qc), .ZN(t3));
  DFF_X1 ry (.D(t3), .CK(clk), .Q(y));
endmodule
