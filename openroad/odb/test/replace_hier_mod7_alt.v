// Linked after the design is loaded: an uninstantiated module with a child.
// Both OuterC and CChild have a net named w.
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
