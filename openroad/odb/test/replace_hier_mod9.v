module top (clk, in1, in2, out1, out2, out3, out4, out5, out6, out7, out8,
    out9, out10);
 input clk;
 input in1;
 input in2;
 output out1;
 output out2;
 output out3;
 output out4;
 output out5;
 output out6;
 output out7;
 output out8;
 output out9;
 output out10;

 wire r1q;
 wire rbq;
 wire tz;
 wire tz2;
 wire pz;
 wire qz;
 wire fb;
 wire lz;
 wire fo2;
 wire lz2;
 wire oz;
 wire oz2;
 wire wz;

 DFF_X1 r1 (.CK(clk),
    .D(in1),
    .Q(r1q));
 DFF_X1 rb (.CK(clk),
    .D(in2),
    .Q(rbq));

 // Port I of NewT reaches t2/b through the feedthrough of its child ft.
 OldT t (.I(r1q), .O(tz));
 DFF_X1 r2 (.CK(clk),
    .D(tz),
    .Q(out1));
 NewT t2 (.I(r1q), .O(tz2));
 DFF_X1 r3 (.CK(clk),
    .D(tz2),
    .Q(out2));

 // Ports A and B of p share a net; port B of q is unconnected.
 OldP p (.A(r1q), .B(r1q), .O(pz));
 OldQ q (.A(r1q), .B(), .O(qz));
 DFF_X1 r4 (.CK(clk),
    .D(pz),
    .Q(out3));
 DFF_X1 r5 (.CK(clk),
    .D(qz),
    .Q(out4));

 // Ports FO and FI of l are tied by a net nothing else is on; on l2 they
 // are not.
 OldL l (.I(r1q), .FO(fb), .FI(fb), .O(lz));
 DFF_X1 r6 (.CK(clk),
    .D(lz),
    .Q(out5));
 NewL l2 (.I(r1q), .FO(fo2), .FI(rbq), .O(lz2));
 DFF_X1 r7 (.CK(clk),
    .D(lz2),
    .Q(out6));
 DFF_X1 r8 (.CK(clk),
    .D(fo2),
    .Q(out7));

 // Port O of NewO drives a pin inside it as well as r10.
 OldO o (.I(r1q), .O(oz));
 DFF_X1 r9 (.CK(clk),
    .D(oz),
    .Q(out8));
 NewO o2 (.I(r1q), .O(oz2));
 DFF_X1 r10 (.CK(clk),
    .D(oz2),
    .Q(out9));

 // Wrap has a child of module Leaf.
 Wrap w (.I(r1q), .O(wz));
 DFF_X1 r11 (.CK(clk),
    .D(wz),
    .Q(out10));
endmodule

module OldT (I, O);
 input I;
 output O;

 BUF_X1 b (.A(I),
    .Z(O));
endmodule

module NewT (I, O);
 input I;
 output O;

 wire w;

 Ft ft (.A(I), .Y(w));
 INV_X1 b (.A(w),
    .ZN(O));
endmodule

module Ft (A, Y);
 input A;
 output Y;

 assign Y = A;
endmodule

module OldP (A, B, O);
 input A;
 input B;
 output O;

 AND2_X1 g (.A1(A),
    .A2(B),
    .ZN(O));
endmodule

module OldQ (A, B, O);
 input A;
 input B;
 output O;

 OR2_X1 g (.A1(A),
    .A2(B),
    .ZN(O));
endmodule

module OldL (I, FO, FI, O);
 input I;
 output FO;
 input FI;
 output O;

 BUF_X1 a (.A(I),
    .Z(FO));
 AND2_X1 g (.A1(FI),
    .A2(I),
    .ZN(O));
endmodule

module NewL (I, FO, FI, O);
 input I;
 output FO;
 input FI;
 output O;

 INV_X1 a (.A(I),
    .ZN(FO));
 OR2_X1 g (.A1(FI),
    .A2(I),
    .ZN(O));
endmodule

module OldO (I, O);
 input I;
 output O;

 BUF_X1 d (.A(I),
    .Z(O));
endmodule

module NewO (I, O);
 input I;
 output O;

 INV_X1 d (.A(I),
    .ZN(O));
 BUF_X1 k (.A(O));
endmodule

module Wrap (I, O);
 input I;
 output O;

 wire t;

 Leaf leaf (.I(I), .O(t));
 BUF_X1 b (.A(t),
    .Z(O));
endmodule

module Leaf (I, O);
 input I;
 output O;

 INV_X1 i (.A(I),
    .ZN(O));
endmodule
