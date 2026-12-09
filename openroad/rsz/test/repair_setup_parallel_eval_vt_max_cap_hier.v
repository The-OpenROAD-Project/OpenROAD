module child(input ck, input data, input side, output q);
  MBFF_X1 ff (.CK(ck), .D0(data), .D1(side), .Q0(q));
endmodule

module top(input ck, input s, input a, input b, output q, output z);
  wire shared;
  BUF_X1 drv (.A(s), .Z(shared));
  child u (.ck(ck), .data(shared), .side(a), .q(q));
  child v (.ck(ck), .data(shared), .side(b), .q(z));
endmodule
