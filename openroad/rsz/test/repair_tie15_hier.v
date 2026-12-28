module top (output out0, output out1, output out2);
  MID mid (.mo0(out0), .mo1(out1), .mo2(out2));
endmodule


module MID (output mo0, output mo1, output mo2);
  wire w;

  LEAF leaf (.lo0(mo0), .lo1(mo1), .lo2(w));
  BUFx2_ASAP7_75t_R load0 (.A(w), .Y(mo2));
endmodule


module LEAF (output lo0, output lo1, output lo2);
  wire n;

  TIEHIx1_ASAP7_75t_R tie0 (.H(n));
  BUFx2_ASAP7_75t_R buf0 (.A(n), .Y(lo0));
  BUFx2_ASAP7_75t_R buf1 (.A(n), .Y(lo1));
  BUFx2_ASAP7_75t_R buf2 (.A(n), .Y(lo2));
endmodule
