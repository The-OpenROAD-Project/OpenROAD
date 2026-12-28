module top(input ck, input a, input b, input c, input d, output q, output z,
           output y);
  MBFF_X1 ff (.CK(ck), .D0(a), .D1(c), .Q0(q));
  MBFF_X1 gg (.CK(ck), .D0(b), .D1(q), .Q0(z));
  MBFF_X1 hh (.CK(ck), .D0(d), .D1(y), .Q0(y));
endmodule
