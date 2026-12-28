// Sequential repair_power tests: LVT flip-flops driven through RVT buffers
// so SequentialTimingEstimator exercises D/SI/SE setup checks, fanin
// siblings, and unconstrained outputs.
module top (clk, d0, d1, d2, si2, se, q0, q1, q2, sib_out);
 input clk;
 input d0;
 input d1;
 input d2;
 input si2;
 input se;
 output q0;
 output q1;
 output q2;
 output sib_out;
 wire n0;
 wire n1;
 wire n2;
 wire nsi2;
 wire nse;

 BUF_X1 b0 (.A(d0), .Z(n0));
 DFF_X1_L ff0 (.D(n0), .CK(clk), .Q(q0));
 BUF_X1 b1 (.A(d1), .Z(n1));
 DFF_X1_L ff1 (.D(n1), .CK(clk), .Q(q1));
 BUF_X1 b2 (.A(d2), .Z(n2));
 BUF_X1 bsi2 (.A(si2), .Z(nsi2));
 BUF_X1 bse (.A(se), .Z(nse));
 BUF_X1 b_sib (.A(nse), .Z(sib_out));
 SDFF_X1_L ff2 (.D(n2), .SI(nsi2), .SE(nse), .CK(clk), .Q(q2));
endmodule
