module partition_std_cells (in0, out0);
  input in0;
  output out0;
  wire w0, w1, w2, w3, w4, w5, w6, w7;

  BUF_X1 b0 ( .A(in0), .Z(w0) );
  BUF_X1 b1 ( .A(w0), .Z(w1) );
  BUF_X1 b2 ( .A(w1), .Z(w2) );
  BUF_X1 b3 ( .A(w2), .Z(w3) );
  HM_100x100_1x1 m0 ( .I1(w3), .O1(w4) );
  BUF_X1 b4 ( .A(w4), .Z(w5) );
  BUF_X1 b5 ( .A(w5), .Z(w6) );
  BUF_X1 b6 ( .A(w6), .Z(w7) );
  BUF_X1 b7 ( .A(w7), .Z(out0) );

endmodule
