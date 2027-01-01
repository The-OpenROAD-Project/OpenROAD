module partition_macros (in0, out0);
  input in0;
  output out0;
  wire w0, w1, w2, w3, w4, w5;

  BUF_X1 b0 ( .A(in0), .Z(w0) );
  HM_100x100_1x1 m0 ( .I1(w0), .O1(w1) );
  BUF_X1 b1 ( .A(w1), .Z(w2) );
  HM_100x100_1x1 m1 ( .I1(w2), .O1(w3) );
  BUF_X1 b2 ( .A(w3), .Z(w4) );
  HM_100x100_1x1 m2 ( .I1(w4), .O1(w5) );
  BUF_X1 b3 ( .A(w5), .Z(out0) );

endmodule
