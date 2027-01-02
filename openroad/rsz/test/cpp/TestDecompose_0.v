module top (clk,
    in_crit,
    in1,
    in2,
    in3,
    in4,
    in5,
    in6,
    in7,
    in8,
    in9,
    in10,
    out_q);
 input clk;
 input in_crit;
 input in1;
 input in2;
 input in3;
 input in4;
 input in5;
 input in6;
 input in7;
 input in8;
 input in9;
 input in10;
 output out_q;

 wire c0, c1, c2, c3, c4, c5;
 wire e1, e2, e3, e4, e5, e6, e7, e8, e9, e10;
 wire n_aoi, n_nand, n_d;

 BUF_X2 b_c0 (.A(in_crit), .Z(c0));
 BUF_X2 b_c1 (.A(c0), .Z(c1));
 BUF_X2 b_c2 (.A(c1), .Z(c2));
 BUF_X2 b_c3 (.A(c2), .Z(c3));
 BUF_X2 b_c4 (.A(c3), .Z(c4));
 BUF_X2 b_c5 (.A(c4), .Z(c5));

 BUF_X2 b_e1 (.A(in1), .Z(e1));
 BUF_X2 b_e2 (.A(in2), .Z(e2));
 BUF_X2 b_e3 (.A(in3), .Z(e3));
 BUF_X2 b_e4 (.A(in4), .Z(e4));
 BUF_X2 b_e5 (.A(in5), .Z(e5));
 BUF_X2 b_e6 (.A(in6), .Z(e6));
 BUF_X2 b_e7 (.A(in7), .Z(e7));
 BUF_X2 b_e8 (.A(in8), .Z(e8));
 BUF_X2 b_e9 (.A(in9), .Z(e9));
 BUF_X2 b_e10 (.A(in10), .Z(e10));

 AOI222_X4 u_aoi (.A1(c5), .A2(e1), .B1(e2), .B2(e3), .C1(e4), .C2(e5), .ZN(n_aoi));
 NAND4_X4 u_nand (.A1(n_aoi), .A2(e6), .A3(e7), .A4(e8), .ZN(n_nand));
 OAI222_X4 u_oai (.A1(n_nand), .A2(e9), .B1(e6), .B2(e10), .C1(e7), .C2(e8), .ZN(n_d));

 DFF_X1 u_ff (.D(n_d), .CK(clk), .Q(out_q));
endmodule
