module top (in);
 input in;

 wire net3;
 wire n2;

 H0 h0 (.n1(net3),
    .h0_in(in),
    .h0_out(n2));
 H1 h1 (.net2(net3),
    .h1_in(n2));
endmodule
module H0 (n1,
    h0_in,
    h0_out);
 output n1;
 input h0_in;
 output h0_out;


 BUF_X1 buf0 (.A(n1),
    .Z(h0_out));
 BUF_X1 drvr (.A(h0_in),
    .Z(n1));
 BUF_X1 nontarget0 (.A(n1));
endmodule
module H1 (net2,
    h1_in);
 input net2;
 input h1_in;

 wire net1;
 wire n3;

 BUF_X1 buf1 (.A(h1_in),
    .Z(n3));
 BUF_X1 load0 (.A(net1));
 BUF_X1 load1 (.A(net1));
 BUF_X1 new_buf1 (.A(net2),
    .Z(net1));
endmodule
