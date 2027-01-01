module scan_hier (clock,
    in1,
    out1,
    out2);
 input clock;
 input in1;
 output out1;
 output out2;

 wire top_q;

 sky130_fd_sc_hd__dfxtp_1 w_ff (.D(in1),
    .Q(top_q),
    .CLK(clock));
 sky130_fd_sc_hd__dfxtp_1 w_open (.D(in1),
    .CLK(clock));
 bank_a u_a (.clock(clock),
    .d(top_q),
    .q(out1));
 bank_b u_b (.clock(clock),
    .d(top_q),
    .q(out2));
endmodule
module bank_a (clock,
    d,
    q);
 input clock;
 input d;
 output q;

 wire mid;
 wire last;

 sky130_fd_sc_hd__dfxtp_1 ff_a1 (.D(d),
    .Q(mid),
    .CLK(clock));
 sky130_fd_sc_hd__dfxtp_1 ff_a2 (.D(mid),
    .Q(last),
    .CLK(clock));
 sky130_fd_sc_hd__dfxtp_1 ff_a3 (.D(mid),
    .CLK(clock));
 sky130_fd_sc_hd__inv_1 inv_a (.A(last),
    .Y(q));
endmodule
module bank_b (clock,
    d,
    q);
 input clock;
 input d;
 output q;

 wire mid;
 wire last;

 sky130_fd_sc_hd__dfxtp_1 ff_b1 (.D(d),
    .Q(mid),
    .CLK(clock));
 sky130_fd_sc_hd__dfxtp_1 ff_b2 (.D(mid),
    .Q(last),
    .CLK(clock));
 sky130_fd_sc_hd__inv_1 inv_b (.A(last),
    .Y(q));
endmodule
