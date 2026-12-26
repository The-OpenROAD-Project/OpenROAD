// pair (Pair) drives Y and Z from A with two cells, so its Y and A are on
// different nets outside.  PairB connects Y to A through the feedthrough ft,
// and PairC, instantiated nowhere, does only that.
module top (clk);
 input clk;

 wire r1q;
 wire py;
 wire pz;
 wire p2y;
 wire p2z;

 DFF_X1 r1 (.CK(clk), .Q(r1q));
 Pair pair (.A(r1q), .Y(py), .Z(pz));
 PairB pair2 (.A(r1q), .Y(p2y), .Z(p2z));
 DFF_X1 r2 (.D(py), .CK(clk));
 DFF_X1 r3 (.D(pz), .CK(clk));
 DFF_X1 r4 (.D(p2y), .CK(clk));
 DFF_X1 r5 (.D(p2z), .CK(clk));
endmodule

module Pair (A, Y, Z);
 input A;
 output Y;
 output Z;
 BUF_X1 p1 (.A(A), .Z(Y));
 BUF_X1 p2 (.A(A), .Z(Z));
endmodule

module PairB (A, Y, Z);
 input A;
 output Y;
 output Z;
 Feed ft (.A(A), .Y(Y));
 BUF_X1 q1 (.A(A), .Z(Z));
endmodule

(* implements_operator = "PairC" *)
module PairC (A, Y, Z);
 input A;
 output Y;
 output Z;
 Feed ft (.A(A), .Y(Y));
endmodule

module Feed (A, Y);
 input A;
 output Y;
 assign Y = A;
endmodule
