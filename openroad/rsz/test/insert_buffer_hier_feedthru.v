module top (input in, output out);
  wire n;

  BUF_X1 drv (.A(in), .Z(n));
  SUB sub (.a(n), .y(out));
  LEAF leaf (.a(n));
endmodule


// The input feeds a cell and also passes through to an output.
module SUB (input a, output y);
  BUF_X1 load0 (.A(a), .Z());
  assign y = a;
endmodule


module LEAF (input a);
  BUF_X1 load0 (.A(a), .Z());
endmodule
