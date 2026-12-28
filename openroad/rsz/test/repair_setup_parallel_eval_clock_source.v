module top(input ck, input aux, input sel, input d0, input d1, output q0, output qn0, output q1, output qn1);
  wire qn1_int;
  MBFF_X1 ff (.CK(ck), .D0(d0), .D1(d1), .Q0(q0), .QN0(qn0), .Q1(q1), .QN1(qn1_int));
  MUX2_X1 ckmux (.A(aux), .B(qn1_int), .S(sel), .Z(qn1));
endmodule
