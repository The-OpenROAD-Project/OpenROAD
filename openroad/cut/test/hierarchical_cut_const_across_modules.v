module top(input clk, input a);
  wire child_o, const0;
  LOGIC0_X1 const0_gate (.Z(const0));
  child_module child(.clk(clk), .a(a), .b(const0), .o(child_o));
endmodule

module child_module(input clk, input a, input b, output o);
  wire w;
  OR2_X1 or_gate(.A1(a), .A2(b), .ZN(w));
  DFF_X1 flop(.CK(clk), .D(w), .Q(o));
endmodule
