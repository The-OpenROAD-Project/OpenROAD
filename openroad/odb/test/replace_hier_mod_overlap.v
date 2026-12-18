module top (clk);
 input clk;

 wire r1q;
 wire oz;

 DFF_X1 r1 (.CK(clk), .Q(r1q));
 Outer outer (.A(r1q), .Z(oz));
 DFF_X1 r2 (.D(oz), .CK(clk));
endmodule

module Outer (A, Z);
 input A;
 output Z;
 wire w;
 BUF_X1 b1 (.A(A), .Z(w));
 Mid mid (.A(w), .Z(Z));
endmodule

module Mid (A, Z);
 input A;
 output Z;
 wire w;
 INV_X1 i1 (.A(A), .ZN(w));
 Inner inner (.A(w), .Z(Z));
endmodule

module Inner (A, Z);
 input A;
 output Z;
 INV_X1 i2 (.A(A), .ZN(Z));
endmodule
