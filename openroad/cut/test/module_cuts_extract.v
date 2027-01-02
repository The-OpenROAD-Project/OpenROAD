/* The cone of output_flop/D runs through the module child. With hierarchy
the cone is one cut for the top module and one for child. Nothing outside
child reads its output t.
*/

module child(a, b, y, t);
  input a;
  input b;
  output y;
  output t;

  AND2_X1 child_and (
    .A1(a),
    .A2(b),
    .ZN(t)
  );

  INV_X1 child_inv (
    .A(t),
    .ZN(y)
  );

endmodule

module top(clk, a, b, c, q);
  input clk;
  input a;
  input b;
  input c;
  output q;

  wire child_y;
  wire flop_net;
  wire _unconnected_;

  child u (
    .a(a),
    .b(b),
    .y(child_y),
    .t()
  );

  OR2_X1 top_or (
    .A1(child_y),
    .A2(c),
    .ZN(flop_net)
  );

  DFF_X1 output_flop (
    .CK(clk),
    .D(flop_net),
    .Q(q),
    .QN(_unconnected_)
  );

endmodule
