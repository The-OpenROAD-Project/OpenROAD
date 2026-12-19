module top (
    input clk,
    output zero,
    output one,
    output out
);
  LOGIC0_X1 tie_zero (.Z(zero));
  LOGIC1_X1 tie_one (.Z(one));
  BUF_X1 buffer (.A(clk), .Z(out));
endmodule
