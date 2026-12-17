// One flop broadcasts through an inverter to 64 kept leaf instances,
// each gating a registered input into a flop: a synthesized netlist
// before placement, with every load of the broadcast net in another module.
module drv (clk, x, a);
  input clk;
  input x;
  output a;
  wire r;
  DFF_X1 r_reg (.D(x), .CK(clk), .Q(r));
  INV_X1 inv (.A(r), .ZN(a));
endmodule

module leaf (clk, a, b, y);
  input clk;
  input a;
  input b;
  output y;
  wire br;
  wire n;
  DFF_X1 b_reg (.D(b), .CK(clk), .Q(br));
  AND2_X1 g (.A1(a), .A2(br), .ZN(n));
  DFF_X1 y_reg (.D(n), .CK(clk), .Q(y));
endmodule

module mid (clk, a, b, y);
  input clk;
  input a;
  input [63:0] b;
  output [63:0] y;
  leaf u0 (.clk(clk), .a(a), .b(b[0]), .y(y[0]));
  leaf u1 (.clk(clk), .a(a), .b(b[1]), .y(y[1]));
  leaf u2 (.clk(clk), .a(a), .b(b[2]), .y(y[2]));
  leaf u3 (.clk(clk), .a(a), .b(b[3]), .y(y[3]));
  leaf u4 (.clk(clk), .a(a), .b(b[4]), .y(y[4]));
  leaf u5 (.clk(clk), .a(a), .b(b[5]), .y(y[5]));
  leaf u6 (.clk(clk), .a(a), .b(b[6]), .y(y[6]));
  leaf u7 (.clk(clk), .a(a), .b(b[7]), .y(y[7]));
  leaf u8 (.clk(clk), .a(a), .b(b[8]), .y(y[8]));
  leaf u9 (.clk(clk), .a(a), .b(b[9]), .y(y[9]));
  leaf u10 (.clk(clk), .a(a), .b(b[10]), .y(y[10]));
  leaf u11 (.clk(clk), .a(a), .b(b[11]), .y(y[11]));
  leaf u12 (.clk(clk), .a(a), .b(b[12]), .y(y[12]));
  leaf u13 (.clk(clk), .a(a), .b(b[13]), .y(y[13]));
  leaf u14 (.clk(clk), .a(a), .b(b[14]), .y(y[14]));
  leaf u15 (.clk(clk), .a(a), .b(b[15]), .y(y[15]));
  leaf u16 (.clk(clk), .a(a), .b(b[16]), .y(y[16]));
  leaf u17 (.clk(clk), .a(a), .b(b[17]), .y(y[17]));
  leaf u18 (.clk(clk), .a(a), .b(b[18]), .y(y[18]));
  leaf u19 (.clk(clk), .a(a), .b(b[19]), .y(y[19]));
  leaf u20 (.clk(clk), .a(a), .b(b[20]), .y(y[20]));
  leaf u21 (.clk(clk), .a(a), .b(b[21]), .y(y[21]));
  leaf u22 (.clk(clk), .a(a), .b(b[22]), .y(y[22]));
  leaf u23 (.clk(clk), .a(a), .b(b[23]), .y(y[23]));
  leaf u24 (.clk(clk), .a(a), .b(b[24]), .y(y[24]));
  leaf u25 (.clk(clk), .a(a), .b(b[25]), .y(y[25]));
  leaf u26 (.clk(clk), .a(a), .b(b[26]), .y(y[26]));
  leaf u27 (.clk(clk), .a(a), .b(b[27]), .y(y[27]));
  leaf u28 (.clk(clk), .a(a), .b(b[28]), .y(y[28]));
  leaf u29 (.clk(clk), .a(a), .b(b[29]), .y(y[29]));
  leaf u30 (.clk(clk), .a(a), .b(b[30]), .y(y[30]));
  leaf u31 (.clk(clk), .a(a), .b(b[31]), .y(y[31]));
  leaf u32 (.clk(clk), .a(a), .b(b[32]), .y(y[32]));
  leaf u33 (.clk(clk), .a(a), .b(b[33]), .y(y[33]));
  leaf u34 (.clk(clk), .a(a), .b(b[34]), .y(y[34]));
  leaf u35 (.clk(clk), .a(a), .b(b[35]), .y(y[35]));
  leaf u36 (.clk(clk), .a(a), .b(b[36]), .y(y[36]));
  leaf u37 (.clk(clk), .a(a), .b(b[37]), .y(y[37]));
  leaf u38 (.clk(clk), .a(a), .b(b[38]), .y(y[38]));
  leaf u39 (.clk(clk), .a(a), .b(b[39]), .y(y[39]));
  leaf u40 (.clk(clk), .a(a), .b(b[40]), .y(y[40]));
  leaf u41 (.clk(clk), .a(a), .b(b[41]), .y(y[41]));
  leaf u42 (.clk(clk), .a(a), .b(b[42]), .y(y[42]));
  leaf u43 (.clk(clk), .a(a), .b(b[43]), .y(y[43]));
  leaf u44 (.clk(clk), .a(a), .b(b[44]), .y(y[44]));
  leaf u45 (.clk(clk), .a(a), .b(b[45]), .y(y[45]));
  leaf u46 (.clk(clk), .a(a), .b(b[46]), .y(y[46]));
  leaf u47 (.clk(clk), .a(a), .b(b[47]), .y(y[47]));
  leaf u48 (.clk(clk), .a(a), .b(b[48]), .y(y[48]));
  leaf u49 (.clk(clk), .a(a), .b(b[49]), .y(y[49]));
  leaf u50 (.clk(clk), .a(a), .b(b[50]), .y(y[50]));
  leaf u51 (.clk(clk), .a(a), .b(b[51]), .y(y[51]));
  leaf u52 (.clk(clk), .a(a), .b(b[52]), .y(y[52]));
  leaf u53 (.clk(clk), .a(a), .b(b[53]), .y(y[53]));
  leaf u54 (.clk(clk), .a(a), .b(b[54]), .y(y[54]));
  leaf u55 (.clk(clk), .a(a), .b(b[55]), .y(y[55]));
  leaf u56 (.clk(clk), .a(a), .b(b[56]), .y(y[56]));
  leaf u57 (.clk(clk), .a(a), .b(b[57]), .y(y[57]));
  leaf u58 (.clk(clk), .a(a), .b(b[58]), .y(y[58]));
  leaf u59 (.clk(clk), .a(a), .b(b[59]), .y(y[59]));
  leaf u60 (.clk(clk), .a(a), .b(b[60]), .y(y[60]));
  leaf u61 (.clk(clk), .a(a), .b(b[61]), .y(y[61]));
  leaf u62 (.clk(clk), .a(a), .b(b[62]), .y(y[62]));
  leaf u63 (.clk(clk), .a(a), .b(b[63]), .y(y[63]));
endmodule

module top (clk, x, b, y);
  input clk;
  input x;
  input [63:0] b;
  output [63:0] y;
  wire a;
  drv d (.clk(clk), .x(x), .a(a));
  mid m (.clk(clk), .a(a), .b(b), .y(y));
endmodule
