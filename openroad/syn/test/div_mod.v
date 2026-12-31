module div_mod(
  input  [7:0] a,
  input  [7:0] b,
  output [7:0] y,
  output [7:0] r
);
  assign y = a / b;
  assign r = a % b;
endmodule

module div_mod_signed(
  input  signed [7:0] a,
  input  signed [7:0] b,
  output signed [7:0] y,
  output signed [7:0] r
);
  assign y = a / b;
  assign r = a % b;
endmodule
