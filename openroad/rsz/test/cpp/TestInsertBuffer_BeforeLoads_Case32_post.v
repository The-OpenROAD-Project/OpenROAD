module top (clk,
    in1);
 input clk;
 input in1;

 wire net5869;
 wire net5868;
 wire net848;

 BUF_X1 input920 (.A(net5868),
    .Z(net848));
 swerv swerv (.net1(net5869),
    .clk(clk),
    .ifu_axi_arready(net848));
 BUF_X1 wire5940 (.A(net5869),
    .Z(net5868));
 BUF_X1 wire5941 (.A(in1),
    .Z(net5869));
endmodule
module ifu (net5869,
    clk,
    ifu_axi_arready);
 input net5869;
 input clk;
 input ifu_axi_arready;


 INV_X1 _11393_ (.A(net5869));
endmodule
module swerv (net1,
    clk,
    ifu_axi_arready);
 input net1;
 input clk;
 input ifu_axi_arready;

 wire net;

 INV_X1 _11394_ (.A(net));
 ifu ifu (.net5869(net),
    .clk(clk),
    .ifu_axi_arready(ifu_axi_arready));
 BUF_X4 new_buf (.A(net1),
    .Z(net));
endmodule
