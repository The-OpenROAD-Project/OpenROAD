// Two flops in the two legs of a U-shaped core: each net between them
// runs straight across the notch between the legs.
module polygon_core (clk);
  input clk;
  wire n0, n1;

  DFF_X1 drvr (.D(n1), .CK(clk), .Q(n0), .QN());
  DFF_X1 load (.D(n0), .CK(clk), .Q(n1), .QN());
endmodule
