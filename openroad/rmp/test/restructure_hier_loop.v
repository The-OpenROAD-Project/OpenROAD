module loop_and (fb, a, b, y, z);
  input fb;
  input a;
  input b;
  output y;
  output z;
  wire n1;
  wire n2;
  AND2_X1 g1 (.A1(a), .A2(b), .ZN(n1));
  AND2_X1 g2 (.A1(n1), .A2(a), .ZN(n2));
  AND2_X1 g3 (.A1(n2), .A2(b), .ZN(y));
  OR2_X1 g4 (.A1(fb), .A2(b), .ZN(z));
endmodule

module restructure_hier_loop (clk, in, out);
  input clk;
  input [1:0] in;
  output out;
  wire [1:0] q;
  wire w;
  wire z;
  DFF_X1 r0 (.D(in[0]), .CK(clk), .Q(q[0]));
  DFF_X1 r1 (.D(in[1]), .CK(clk), .Q(q[1]));
  loop_and u1 (.fb(w), .a(q[0]), .b(q[1]), .y(w), .z(z));
  DFF_X1 r_out (.D(z), .CK(clk), .Q(out));
endmodule
