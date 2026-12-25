module top(input clk, input a, input b, input c, output o1, output o2);
  wire child1_o, child1_o2, child2_o, w1, w2, w3;
  child1_module child1(.clk(clk), .a(a), .b(b), .o(child1_o), .o2(child1_o2));
  AND2_X1 gate1(.A1(child1_o), .A2(child1_o2), .ZN(w1));
  INV_X1 gate2(.A(w1), .ZN(w2));
  child2_module child2(.clk(clk), .a(w1), .b(c), .o(child2_o));
  DFF_X1 flop1(.CK(clk), .D(w2), .Q(o1));
  OR2_X1 gate3(.A1(w2), .A2(child2_o), .ZN(w3));
  DFF_X1 flop2(.CK(clk), .D(w3), .Q(o2));
endmodule

module child1_module(input clk, input a, input b, output o, output o2);
  AND2_X1 gate1(.A1(a), .A2(b), .ZN(o));
  DFF_X1 output_flop(.CK(clk), .D(o), .Q(o2));
endmodule

module child2_module(input clk, input a, input b, output o);
  wire nested_o, w1, w2;
  OR2_X1 gate1(.A1(a), .A2(b), .ZN(w1));
  nested_module nested_child(.clk(clk), .a(w1), .b(b), .o(nested_o));
  AND2_X1 gate2(.A1(nested_o), .A2(w1), .ZN(w2));
  DFF_X1 output_flop(.CK(clk), .D(w2), .Q(o));
endmodule

module nested_module(input clk, input a, input b, output o);
  wire w1, w2, w3;
  AND2_X1 gate1(.A1(a), .A2(b), .ZN(w1));
  INV_X1 gate2(.A(w1), .ZN(w2));
  OR2_X1 gate3(.A1(w2), .A2(b), .ZN(w3));
  DFF_X1 output_flop(.CK(clk), .D(w3), .Q(o));
endmodule
