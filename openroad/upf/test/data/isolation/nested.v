module leaf(in1, out1);
  input in1;
  output out1;
  sky130_fd_sc_hd__buf_4 _0_ (
    .A(in1),
    .X(out1)
  );
endmodule

module mid(in1, out1, out2);
  input in1;
  output out1;
  output out2;
  leaf c (
    .in1(in1),
    .out1(out1)
  );
  sky130_fd_sc_hd__buf_4 _1_ (
    .A(out1),
    .X(out2)
  );
endmodule

module nested_top(in1, out1, out2);
  wire p_out1;
  wire p_out2;
  input in1;
  output out1;
  output out2;
  mid p (
    .in1(in1),
    .out1(p_out1),
    .out2(p_out2)
  );
  sky130_fd_sc_hd__buf_4 _2_ (
    .A(p_out1),
    .X(out1)
  );
  sky130_fd_sc_hd__buf_4 _3_ (
    .A(p_out2),
    .X(out2)
  );
endmodule
