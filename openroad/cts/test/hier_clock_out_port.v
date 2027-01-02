// A design for the hier_clock_out_port test.  The clock gate is inside the
// module instance u_gate.  The net it drives has its sinks in the top module
// and is also the output port gclk_o of the design.
module gate_mod (
    input clk_i,
    input en_i,
    output clk_o
);
  CLKGATE_X1 gate (.CK(clk_i), .E(en_i), .GCK(clk_o));
endmodule

module top (
    input clk,
    input en,
    input d,
    output q,
    output gclk_o
);
  wire t0;
  wire t1;
  wire t2;
  wire t3;
  wire t4;
  wire t5;
  wire t6;
  wire t7;
  wire t8;
  wire t9;
  wire t10;
  wire t11;
  wire t12;
  wire t13;
  wire t14;
  wire t15;
  wire t16;
  wire t17;
  wire t18;
  wire t19;
  wire t20;
  wire t21;
  wire t22;
  gate_mod u_gate (.clk_i(clk), .en_i(en), .clk_o(gclk_o));
  DFF_X1 f0 (.CK(gclk_o), .D(d), .Q(t0));
  DFF_X1 f1 (.CK(gclk_o), .D(t0), .Q(t1));
  DFF_X1 f2 (.CK(gclk_o), .D(t1), .Q(t2));
  DFF_X1 f3 (.CK(gclk_o), .D(t2), .Q(t3));
  DFF_X1 f4 (.CK(gclk_o), .D(t3), .Q(t4));
  DFF_X1 f5 (.CK(gclk_o), .D(t4), .Q(t5));
  DFF_X1 f6 (.CK(gclk_o), .D(t5), .Q(t6));
  DFF_X1 f7 (.CK(gclk_o), .D(t6), .Q(t7));
  DFF_X1 f8 (.CK(gclk_o), .D(t7), .Q(t8));
  DFF_X1 f9 (.CK(gclk_o), .D(t8), .Q(t9));
  DFF_X1 f10 (.CK(gclk_o), .D(t9), .Q(t10));
  DFF_X1 f11 (.CK(gclk_o), .D(t10), .Q(t11));
  DFF_X1 f12 (.CK(gclk_o), .D(t11), .Q(t12));
  DFF_X1 f13 (.CK(gclk_o), .D(t12), .Q(t13));
  DFF_X1 f14 (.CK(gclk_o), .D(t13), .Q(t14));
  DFF_X1 f15 (.CK(gclk_o), .D(t14), .Q(t15));
  DFF_X1 f16 (.CK(gclk_o), .D(t15), .Q(t16));
  DFF_X1 f17 (.CK(gclk_o), .D(t16), .Q(t17));
  DFF_X1 f18 (.CK(gclk_o), .D(t17), .Q(t18));
  DFF_X1 f19 (.CK(gclk_o), .D(t18), .Q(t19));
  DFF_X1 f20 (.CK(gclk_o), .D(t19), .Q(t20));
  DFF_X1 f21 (.CK(gclk_o), .D(t20), .Q(t21));
  DFF_X1 f22 (.CK(gclk_o), .D(t21), .Q(t22));
  DFF_X1 f23 (.CK(gclk_o), .D(t22), .Q(q));
endmodule
