// A block with no standard cell: one input port feeds one output port.
module top (a, y);
  input a;
  output y;
  assign y = a;
endmodule
