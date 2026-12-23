module top (
    input  logic       clk,
    input  logic       ce,
    input  logic       we,
    input  logic [5:0] addr,
    input  logic [6:0] wdata,
    input  logic [6:0] wmask,
    output logic [6:0] rdata
);
  fakeram45_64x7 u_ram (
      .clk(clk),
      .ce_in(ce),
      .we_in(we),
      .addr_in(addr),
      .wd_in(wdata),
      .w_mask_in(wmask),
      .rd_out(rdata)
  );
endmodule

module asc_top (
    input  logic       clk,
    input  logic [2:0] a,
    output logic [2:0] y
);
  asc_bus u_asc (
      .clk(clk),
      .a(a),
      .y(y)
  );
endmodule
