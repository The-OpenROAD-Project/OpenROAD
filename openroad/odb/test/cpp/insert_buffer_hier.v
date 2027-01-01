module child (input i, output o);
  wire w;
  INV_X1 c1 (.A(i), .ZN(w));
  INV_X1 c2 (.A(w), .ZN(o));
  INV_X1 c3 (.A(w), .ZN());
endmodule

module top (input a, output y);
  wire n;
  INV_X1 drv (.A(a), .ZN(n));
  child u (.i(n), .o(y));
  INV_X1 ld (.A(n), .ZN());
endmodule
