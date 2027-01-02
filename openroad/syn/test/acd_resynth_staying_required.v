// Four copies of a gate u2 before a half adder g.  In each, the cut of u2
// and the carry output of g leaves g in place for its sum output.
//
// x and y: g is the only reader of u2.  The carry of x goes through a chain.
// z and w: a flop reads u2 too.  The sum of z goes through a chain.
module acd_resynth_staying_required (clk, a, b, d,
    co_x, s_x, co_y, s_y, co_z, s_z, t_z, co_w, s_w, t_w);
  input clk;
  input a;
  input b;
  input d;
  output co_x;
  output s_x;
  output co_y;
  output s_y;
  output co_z;
  output s_z;
  output t_z;
  output co_w;
  output s_w;
  output t_w;
  wire qa;
  wire qb;
  wire qd;
  wire n2_x;
  wire n2_y;
  wire n2_z;
  wire n2_w;
  wire n_co_x;
  wire n_co_y;
  wire n_co_z;
  wire n_co_w;
  wire n_s_x;
  wire n_s_y;
  wire n_s_z;
  wire n_s_w;
  wire c1_x;
  wire c2_x;
  wire c3_x;
  wire c4_x;
  wire c1_z;
  wire c2_z;
  wire c3_z;
  wire c4_z;
  DFF_X1 ra (.D(a), .CK(clk), .Q(qa));
  DFF_X1 rb (.D(b), .CK(clk), .Q(qb));
  DFF_X1 rd (.D(d), .CK(clk), .Q(qd));

  AND2_X1 u2_x (.A1(qa), .A2(qb), .ZN(n2_x));
  HA_X1 g_x (.A(n2_x), .B(qd), .CO(n_co_x), .S(n_s_x));
  INV_X1 i1_x (.A(n_co_x), .ZN(c1_x));
  INV_X1 i2_x (.A(c1_x), .ZN(c2_x));
  INV_X1 i3_x (.A(c2_x), .ZN(c3_x));
  INV_X1 i4_x (.A(c3_x), .ZN(c4_x));
  DFF_X1 r_co_x (.D(c4_x), .CK(clk), .Q(co_x));
  DFF_X1 r_s_x (.D(n_s_x), .CK(clk), .Q(s_x));

  AND2_X1 u2_y (.A1(qa), .A2(qb), .ZN(n2_y));
  HA_X1 g_y (.A(n2_y), .B(qd), .CO(n_co_y), .S(n_s_y));
  DFF_X1 r_co_y (.D(n_co_y), .CK(clk), .Q(co_y));
  DFF_X1 r_s_y (.D(n_s_y), .CK(clk), .Q(s_y));

  AND2_X1 u2_z (.A1(qa), .A2(qb), .ZN(n2_z));
  HA_X1 g_z (.A(n2_z), .B(qd), .CO(n_co_z), .S(n_s_z));
  INV_X1 i1_z (.A(n_s_z), .ZN(c1_z));
  INV_X1 i2_z (.A(c1_z), .ZN(c2_z));
  INV_X1 i3_z (.A(c2_z), .ZN(c3_z));
  INV_X1 i4_z (.A(c3_z), .ZN(c4_z));
  DFF_X1 r_co_z (.D(n_co_z), .CK(clk), .Q(co_z));
  DFF_X1 r_s_z (.D(c4_z), .CK(clk), .Q(s_z));
  DFF_X1 r_t_z (.D(n2_z), .CK(clk), .Q(t_z));

  AND2_X1 u2_w (.A1(qa), .A2(qb), .ZN(n2_w));
  HA_X1 g_w (.A(n2_w), .B(qd), .CO(n_co_w), .S(n_s_w));
  DFF_X1 r_co_w (.D(n_co_w), .CK(clk), .Q(co_w));
  DFF_X1 r_s_w (.D(n_s_w), .CK(clk), .Q(s_w));
  DFF_X1 r_t_w (.D(n2_w), .CK(clk), .Q(t_w));
endmodule
