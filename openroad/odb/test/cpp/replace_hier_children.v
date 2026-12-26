// replace_hier_module on modules with child module instances.
// outer (Outer) holds mid (Mid), which holds inner (Inner).
// outer2 (OuterB) holds ft (Feed), a feedthrough, and sub (Sub).
// OuterC is instantiated nowhere: it is linked into a child block as an
// alternative, as arithmetic modules are, with its child c (CChild).  Both
// OuterC and CChild have a net named w.
module top (clk);
 input clk;

 wire r1q;
 wire oz;
 wire o2z;

 DFF_X1 r1 (.CK(clk), .Q(r1q));
 Outer outer (.A(r1q), .Z(oz));
 OuterB outer2 (.A(r1q), .Z(o2z));
 DFF_X1 r2 (.D(oz), .CK(clk));
 DFF_X1 r3 (.D(o2z), .CK(clk));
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

// A reaches b2 only through the feedthrough ft.
module OuterB (A, Z);
 input A;
 output Z;
 wire w;
 wire x;
 Feed ft (.A(A), .Y(w));
 BUF_X2 b2 (.A(w), .Z(x));
 Sub sub (.A(x), .Z(Z));
endmodule

module Feed (A, Y);
 input A;
 output Y;
 assign Y = A;
endmodule

module Sub (A, Z);
 input A;
 output Z;
 wire w;
 INV_X1 s1 (.A(A), .ZN(w));
 INV_X2 s2 (.A(w), .ZN(Z));
endmodule

(* implements_operator = "OuterC" *)
module OuterC (A, Z);
 input A;
 output Z;
 wire w;
 INV_X1 c0 (.A(A), .ZN(w));
 CChild c (.A(w), .Z(Z));
endmodule

module CChild (A, Z);
 input A;
 output Z;
 wire w;
 BUF_X1 c1 (.A(A), .Z(w));
 INV_X1 c2 (.A(w), .ZN(Z));
endmodule
