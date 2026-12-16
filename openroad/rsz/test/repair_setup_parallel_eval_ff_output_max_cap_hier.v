module child(input ck, input d, input feedback, output q);
  MBFF_X1 ff (.CK(ck), .D0(d), .D1(feedback), .Q0(q));
endmodule

module top(input ck, input d, output y);
  child u (.ck(ck), .d(d), .feedback(y), .q(y));
endmodule
