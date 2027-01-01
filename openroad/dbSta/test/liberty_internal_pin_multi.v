module top (in, out0, out1);
  input in;
  output out0;
  output out1;
  BLK u (.A(in), .Z(out0));
  BLK v (.A(in), .Z(out1));
endmodule
