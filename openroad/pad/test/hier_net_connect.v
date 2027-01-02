module core (input a, output y);
  wire n;
  INV_X1 u1 (.A(a), .ZN(n));
  INV_X1 u2 (.A(n), .ZN(y));
endmodule

module top (inout p_in, inout p_out);
  wire c_in, c_out, no_port, core_a, core_y;
  PADCELL_SIG_V u_in (.PAD(p_in), .Y(c_in));
  PADCELL_SIG_V u_out (.PAD(p_out), .A(c_out));
  PADCELL_SIG_V u_np (.PAD(no_port), .Y(core_a));
  core u_core (.a(c_in), .y(c_out));
  INV_X1 u_inv (.A(core_a), .ZN(core_y));
endmodule
