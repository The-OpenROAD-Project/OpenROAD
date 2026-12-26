// An arithmetic instance (MACC) with another one (ALU) inside it, each on
// a critical path.
module top (clk);
 input clk;
 wire r1q;
 wire z1;
 wire z2;
 DFF_X1 r1 (.CK(clk), .Q(r1q));
 MACC_8_BOOTH m (.A(r1q), .Z1(z1), .Z2(z2));
 DFF_X1 r2 (.D(z1), .CK(clk));
 DFF_X1 r3 (.D(z2), .CK(clk));
endmodule

(* implements_operator = "MACC_8" *)
(* architecture = "BOOTH" *)
module MACC_8_BOOTH (A, Z1, Z2);
 input A;
 output Z1;
 output Z2;
 wire w1;
 wire w2;
 wire w3;
 INV_X1 g1 (.A(A), .ZN(w1));
 INV_X1 g2 (.A(w1), .ZN(w2));
 INV_X1 g3 (.A(w2), .ZN(w3));
 INV_X1 g4 (.A(w3), .ZN(Z1));
 ALU_8_HAN_CARLSON a (.A(A), .Z(Z2));
endmodule

(* implements_operator = "ALU_8" *)
(* architecture = "HAN_CARLSON" *)
module ALU_8_HAN_CARLSON (A, Z);
 input A;
 output Z;
 wire w1;
 wire w2;
 wire w3;
 BUF_X1 b1 (.A(A), .Z(w1));
 BUF_X1 b2 (.A(w1), .Z(w2));
 BUF_X1 b3 (.A(w2), .Z(w3));
 BUF_X1 b4 (.A(w3), .Z(Z));
endmodule

(* implements_operator = "MACC_8" *)
(* architecture = "BASE" *)
module MACC_8_BASE (A, Z1, Z2);
 input A;
 output Z1;
 output Z2;
 wire w1;
 INV_X4 g1 (.A(A), .ZN(w1));
 INV_X4 g2 (.A(w1), .ZN(Z1));
 ALU_8_BRENT_KUNG a (.A(A), .Z(Z2));
endmodule

(* implements_operator = "ALU_8" *)
(* architecture = "KOGGE_STONE" *)
module ALU_8_KOGGE_STONE (A, Z);
 input A;
 output Z;
 wire w1;
 BUF_X4 b1 (.A(A), .Z(w1));
 BUF_X4 b2 (.A(w1), .Z(Z));
endmodule

(* implements_operator = "ALU_8" *)
(* architecture = "BRENT_KUNG" *)
module ALU_8_BRENT_KUNG (A, Z);
 input A;
 output Z;
 wire w1;
 wire w2;
 BUF_X2 b1 (.A(A), .Z(w1));
 BUF_X2 b2 (.A(w1), .Z(w2));
 BUF_X2 b3 (.A(w2), .Z(Z));
endmodule
