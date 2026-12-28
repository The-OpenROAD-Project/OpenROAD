// The child instance has the name of the top module, and its ports have the
// names of the ports of the top module.
module sub (in1,
    out1);
 input in1;
 output out1;

 BUF_X1 b1 (.A(in1),
    .Z(out1));
endmodule

module top (in1,
    out1);
 input in1;
 output out1;

 wire n1;

 sub top (.in1(in1),
    .out1(n1));
 BUF_X1 u3 (.A(n1),
    .Z(out1));
endmodule
