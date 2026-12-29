module partition_std_cells_and_macros (in0, out0);
  input in0;
  output out0;
  wire w0, w1, w2, w3, w4, w5, w6, w7, w8, w9, w10, w11;

  BUF_X1 b0 ( .A(in0), .Z(w0) );
  BUF_X1 b1 ( .A(w0), .Z(w1) );
  BUF_X1 b2 ( .A(w1), .Z(w2) );
  BUF_X1 b3 ( .A(w2), .Z(w3) );
  HM_100x100_1x1 m0 ( .I1(w3), .O1(w4) );
  HM_100x100_1x1 m1 ( .I1(w4), .O1(w5) );
  HM_100x100_1x1 m2 ( .I1(w5), .O1(w6) );
  HM_100x100_1x1 m3 ( .I1(w6), .O1(w7) );
  HM_100x100_1x1 m4 ( .I1(w7), .O1(w8) );
  BUF_X1 b4 ( .A(w8), .Z(w9) );
  BUF_X1 b5 ( .A(w9), .Z(w10) );
  BUF_X1 b6 ( .A(w10), .Z(w11) );
  BUF_X1 b7 ( .A(w11), .Z(out0) );

endmodule
