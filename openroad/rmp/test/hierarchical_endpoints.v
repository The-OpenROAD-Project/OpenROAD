module top(input clk, input a, input b, output o, output o2, output o3);
  child_module child(.clk(clk), .a(a), .b(b), .o(o), .o2(o2), .o3(o3));
endmodule

module child_module(input clk, input a, input b, output o, output o2, output o3);
  wire buffered_clk;

  NAND2_X1 gate(.A1(a), .A2(b), .ZN(o));
  BUF_X1 buf(.A(a), .Z(o2));
  BUF_X1 clk_buf(.A(clk), .Z(buffered_clk));
  DFF_X1 flop(.CK(buffered_clk), .D(b), .Q(o3));
  NAND2_X1 gate2(.A1(o), .A2(b));
endmodule
