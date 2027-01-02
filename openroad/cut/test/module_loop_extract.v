/* Output y1 of the module child is wired back to its input a2 in the top
module. Inside child the gate on y1 and the gate on a2 are on two nets.
*/

module child(a, b, a2, y1, y);
  input a;
  input b;
  input a2;
  output y1;
  output y;

  AND2_X1 drives_y1 (
    .A1(a),
    .A2(b),
    .ZN(y1)
  );

  OR2_X1 reads_a2 (
    .A1(a2),
    .A2(b),
    .ZN(y)
  );

endmodule

module top(clk, a, b, q);
  input clk;
  input a;
  input b;
  output q;

  wire back;
  wire flop_net;
  wire _unconnected_;

  child u (
    .a(a),
    .b(b),
    .a2(back),
    .y1(back),
    .y(flop_net)
  );

  DFF_X1 output_flop (
    .CK(clk),
    .D(flop_net),
    .Q(q),
    .QN(_unconnected_)
  );

endmodule
