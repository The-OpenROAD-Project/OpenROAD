module child(input clk, input a, output y, output o);
  wire d;
  INV_X1 sink (.A(o), .ZN(d));
  INV_X1 source (.A(a), .ZN(o));
  DFF_X1 flop (.CK(clk), .D(d), .Q(y));
endmodule

module top(input clk, input a, output y);
  wire unused;
  child u (.clk(clk), .a(a), .y(y), .o(unused));
endmodule
