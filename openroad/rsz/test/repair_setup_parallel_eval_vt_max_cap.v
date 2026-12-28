module top(input ck, input a, input b, input s, output q, output z);
  wire shared;
  BUF_X1 drv (.A(s), .Z(shared));
  MBFF_X1 ff (.CK(ck), .D0(a), .D1(shared), .Q0(q));
  MBFF_X1 gg (.CK(ck), .D0(b), .D1(shared), .Q0(z));
endmodule
