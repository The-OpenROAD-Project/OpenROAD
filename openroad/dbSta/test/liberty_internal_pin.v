module top (in, out);
  input in;
  output out;
  BLK u (.A(in), .Z(out));
endmodule
