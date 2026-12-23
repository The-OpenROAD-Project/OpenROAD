// Two implementations of the same operator. u_alu uses the slow one, and
// u_keep instantiates the fast one, so both modules are in the design.
module ALU_1_HAN_CARLSON (A, B, Y);
  input A, B;
  output Y;
  wire n0, n1, n2, n3;
  AND2_X1 u0 (.A1(A), .A2(B), .ZN(n0));
  BUF_X1 u1 (.A(n0), .Z(n1));
  BUF_X1 u2 (.A(n1), .Z(n2));
  BUF_X1 u3 (.A(n2), .Z(n3));
  BUF_X1 u4 (.A(n3), .Z(Y));
endmodule

module ALU_1_KOGGE_STONE (A, B, Y);
  input A, B;
  output Y;
  AND2_X1 u0 (.A1(A), .A2(B), .ZN(Y));
endmodule

module top (clk, a, b, y, z);
  input clk, a, b;
  output y, z;
  wire qa, qb, alu, keep;
  DFF_X1 ra (.CK(clk), .D(a), .Q(qa));
  DFF_X1 rb (.CK(clk), .D(b), .Q(qb));
  ALU_1_HAN_CARLSON u_alu (.A(qa), .B(qb), .Y(alu));
  ALU_1_KOGGE_STONE u_keep (.A(qa), .B(qb), .Y(keep));
  DFF_X1 ry (.CK(clk), .D(alu), .Q(y));
  DFF_X1 rz (.CK(clk), .D(keep), .Q(z));
endmodule
