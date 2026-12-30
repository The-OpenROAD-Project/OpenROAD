/* The cone of output_flop/D holds and_output, a net that no cell outside the
cone uses. Replacing the cone deletes that net.
*/

module top(clk, a, b, c);
  input clk;
  input a;
  input b;
  output c;

  wire flop_net;
  wire and_output;
  wire _unconnected_;

  AND2_X1 _403_ (
    .A1(a),
    .A2(b),
    .ZN(and_output)
  );

  INV_X1 _400_ (
    .A(and_output),
    .ZN(flop_net)
  );

  DFF_X1 output_flop (
    .CK(clk),
    .D(flop_net),
    .Q(c),
    .QN(_unconnected_)
  );

endmodule
