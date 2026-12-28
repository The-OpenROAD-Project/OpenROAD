// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "driver.h"
#include "elab_testcases.h"
#include "equivalence_check.h"
#include "flow/constant_fold.h"
#include "flow/import.h"
#include "gtest/gtest.h"
#include "syn/ir/Bundle.h"
#include "syn/ir/Graph.h"
#include "syn/ir/Instance.h"
#include "syn/ir/TritModel.h"
#include "syn/synthesis.h"
#include "tst/fixture.h"

int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace {

// Elaborates `gate_sv` and `gold_sv` (both must define a module named `top`)
// and checks that the gate is bit-for-bit equivalent to the reference, both
// before and after bitblasting the gate.
void expectEquivalentToReference(std::string_view gate_sv,
                                 std::string_view gold_sv)
{
  auto gate = syn::elaborateText(std::string(gate_sv), {"--top", "top"});
  ASSERT_TRUE(gate) << "Gate elaboration failed";
  auto gold = syn::elaborateText(std::string(gold_sv), {"--top", "top"});
  ASSERT_TRUE(gold) << "Reference elaboration failed";
  gate->normalize();
  gold->normalize();
  EXPECT_TRUE(syn::equivalenceCheck(*gold,
                                    *gate,
                                    /*inputsDefined=*/true,
                                    /*allowRefinement=*/false));

  syn::constantFold(*gate);
  gate->normalize();
  syn::bitblast(*gate, /*blast_arith=*/true);
  gate->normalize();
  EXPECT_TRUE(syn::equivalenceCheck(*gold,
                                    *gate,
                                    /*inputsDefined=*/true,
                                    /*allowRefinement=*/false));
}

}  // namespace

// Regression for issue #12730: a write to a variable part select must not be
// dropped for non-zero indices. The frontend emits the write as a shift by the
// negated (signed) index.
TEST(ElabTest, VariablePartSelectWrite)
{
  expectEquivalentToReference(
      R"(
module top(input [3:0] d, input [1:0] i, output reg [15:0] y);
  always_comb begin y = 16'h0; y[i*4 +: 4] = d; end
endmodule
)",
      R"(
module top(input [3:0] d, input [1:0] i, output reg [15:0] y);
  always_comb begin
    case (i)
      2'd0: y = {12'h000, d};
      2'd1: y = {8'h00, d, 4'h0};
      2'd2: y = {4'h0, d, 8'h00};
      2'd3: y = {d, 12'h000};
    endcase
  end
endmodule
)");
}

TEST(ElabTest, VariablePartSelectReadDescending)
{
  expectEquivalentToReference(
      R"(
module top(input [15:0] data, input [1:0] i, output [3:0] y);
  assign y = data[i*4 +: 4];
endmodule
)",
      R"(
module top(input [15:0] data, input [1:0] i, output reg [3:0] y);
  always_comb begin
    case (i)
      2'd0: y = data[3:0];
      2'd1: y = data[7:4];
      2'd2: y = data[11:8];
      2'd3: y = data[15:12];
    endcase
  end
endmodule
)");
}

TEST(ElabTest, VariablePartSelectWriteAscending)
{
  expectEquivalentToReference(
      R"(
module top(input [3:0] d, input [1:0] i, output reg [0:15] y);
  always_comb begin y = 16'h0; y[i*4 +: 4] = d; end
endmodule
)",
      R"(
module top(input [3:0] d, input [1:0] i, output reg [0:15] y);
  always_comb begin
    case (i)
      2'd0: y = {d, 12'h000};
      2'd1: y = {4'h0, d, 8'h00};
      2'd2: y = {8'h00, d, 4'h0};
      2'd3: y = {12'h000, d};
    endcase
  end
endmodule
)");
}

TEST(ElabTest, VariablePartSelectReadAscending)
{
  expectEquivalentToReference(
      R"(
module top(input [0:15] data, input [1:0] i, output [3:0] y);
  assign y = data[i*4 +: 4];
endmodule
)",
      R"(
module top(input [0:15] data, input [1:0] i, output reg [3:0] y);
  always_comb begin
    case (i)
      2'd0: y = data[0:3];
      2'd1: y = data[4:7];
      2'd2: y = data[8:11];
      2'd3: y = data[12:15];
    endcase
  end
endmodule
)");
}

TEST(ElabTest, VariablePackedArrayRead)
{
  expectEquivalentToReference(
      R"(
module top(input [3:0][7:0] data, input [1:0] i, output [7:0] y);
  assign y = data[i];
endmodule
)",
      R"(
module top(input [3:0][7:0] data, input [1:0] i, output reg [7:0] y);
  always_comb begin
    case (i)
      2'd0: y = data[0];
      2'd1: y = data[1];
      2'd2: y = data[2];
      2'd3: y = data[3];
    endcase
  end
endmodule
)");
}

TEST(ElabTest, VariablePackedArrayWrite)
{
  expectEquivalentToReference(
      R"(
module top(input [7:0] d, input [1:0] i, output reg [3:0][7:0] y);
  always_comb begin y = '0; y[i] = d; end
endmodule
)",
      R"(
module top(input [7:0] d, input [1:0] i, output reg [3:0][7:0] y);
  always_comb begin
    case (i)
      2'd0: y = {8'h00, 8'h00, 8'h00, d};
      2'd1: y = {8'h00, 8'h00, d, 8'h00};
      2'd2: y = {8'h00, d, 8'h00, 8'h00};
      2'd3: y = {d, 8'h00, 8'h00, 8'h00};
    endcase
  end
endmodule
)");
}

TEST(ElabTest, VariablePartSelectWriteOutOfRange)
{
  expectEquivalentToReference(
      R"(
module top(input [3:0] d, input [3:0] i, output reg [15:0] y);
  always_comb begin y = 16'h0; y[i*4 +: 4] = d; end
endmodule
)",
      R"(
module top(input [3:0] d, input [3:0] i, output reg [15:0] y);
  always_comb begin
    case (i)
      4'd0: y = {12'h000, d};
      4'd1: y = {8'h00, d, 4'h0};
      4'd2: y = {4'h0, d, 8'h00};
      4'd3: y = {d, 12'h000};
      default: y = 16'h0000;
    endcase
  end
endmodule
)");
}

// Wide shift amounts must saturate on any high amount bit; the barrel
// shifter must not stop after checking only the first out-of-range bit.
TEST(ElabTest, WideShiftAmountBitblast)
{
  expectEquivalentToReference(
      R"(
module top(input [7:0] data, input [4:0] sh, output [7:0] y);
  assign y = data >> sh;
endmodule
)",
      R"(
module top(input [7:0] data, input [4:0] sh, output reg [7:0] y);
  always_comb begin
    case (sh)
      5'd0: y = data;
      5'd1: y = {1'b0, data[7:1]};
      5'd2: y = {2'b0, data[7:2]};
      5'd3: y = {3'b0, data[7:3]};
      5'd4: y = {4'b0, data[7:4]};
      5'd5: y = {5'b0, data[7:5]};
      5'd6: y = {6'b0, data[7:6]};
      5'd7: y = {7'b0, data[7]};
      default: y = 8'h00;
    endcase
  end
endmodule
)");
}

// Regression test for unique case (1'b1) with non-constant case items.
TEST(ElabTest, VariableIndexArrayWrite)
{
  auto result = syn::elaborateText(R"(
    module top (
        input  logic       clk,
        input  logic       rst_n,
        input  logic       wr_en,
        input  logic [1:0] wr_idx,
        input  logic [7:0] wr_data,
        input  logic [1:0] rd_idx,
        output logic [7:0] rd_data
    );
        typedef struct packed {
            logic       valid;
            logic [7:0] data;
        } entry_t;

        entry_t [3:0] mem_q, mem_n;

        always_comb begin
            mem_n = mem_q;
            if (wr_en) begin
                mem_n[wr_idx] = '{valid: 1'b1, data: wr_data};
            end
        end

        always_ff @(posedge clk or negedge rst_n) begin
            if (!rst_n)
                mem_q <= '0;
            else
                mem_q <= mem_n;
        end

        assign rd_data = mem_q[rd_idx].data;
    endmodule
  )",
                                   {"--top", "top"});
  ASSERT_TRUE(result) << "Elaboration failed";

  syn::Graph& g = *result;
  g.normalize();

  // SAT-check the write semantics: when wr_en=1, after one clock the
  // entry at index wr_idx must hold {valid:1, data:wr_data}.  We probe
  // the next state by reading it through rd_data with rd_idx==wr_idx;
  // this is a one-cycle unroll built from two TritModels of the same
  // graph, linked by m2's Dff outputs (= "mem_q on cycle 2") to m1's
  // Dff data inputs (= "mem_n on cycle 1").
  //
  // Regression: before the polarity fix, wr_data was routed to the
  // *non-matching* entries, so rd_data of mem_q[wr_idx] would not
  // observe wr_data and the SAT query found a counter-example.

  auto inputs_map = g.collectInputs();
  auto outputs_map = g.collectOutputs();
  ASSERT_TRUE(inputs_map.contains("wr_en"));
  ASSERT_TRUE(inputs_map.contains("rst_n"));
  ASSERT_TRUE(inputs_map.contains("wr_idx"));
  ASSERT_TRUE(inputs_map.contains("wr_data"));
  ASSERT_TRUE(inputs_map.contains("rd_idx"));
  ASSERT_TRUE(outputs_map.contains("rd_data"));

  syn::BundleView wr_en = inputs_map.at("wr_en");
  syn::BundleView rst_n = inputs_map.at("rst_n");
  syn::BundleView wr_idx = inputs_map.at("wr_idx");
  syn::BundleView wr_data = inputs_map.at("wr_data");
  syn::BundleView rd_idx = inputs_map.at("rd_idx");
  syn::BundleView rd_data = outputs_map.at("rd_data");

  // Aggregate all Dff data inputs and outputs in matching order, so
  // dff_in[i] is the data bit that captures into dff_out[i].
  syn::Bundle dff_in, dff_out;
  g.forEachInstance([&](const syn::Instance* inst) {
    if (auto* dff = inst->try_as<syn::Dff>()) {
      dff_in.append(dff->data());
      dff_out.append(g.output(inst));
    }
  });
  ASSERT_GT(dff_in.width(), 0u);
  ASSERT_EQ(dff_in.width(), dff_out.width());

  syn::Bundle all_inputs;
  for (auto& [name, bv] : inputs_map) {
    all_inputs.append(bv);
  }
  syn::Bundle support;
  support.append(all_inputs);
  support.append(dff_out);

  syn::Solver solver;
  syn::TritModel m1(solver, g), m2(solver, g);
  m1.encodeCone(support, dff_in);
  m2.encodeCone(support, rd_data);

  auto eq = [&](int v1, int v2) {
    solver.addClause({v1, -v2});
    solver.addClause({-v1, v2});
  };

  // Link m2.dff_out[i] (current state on cycle 2) to m1.dff_in[i]
  // (next state computed on cycle 1).
  for (uint32_t i = 0; i < dff_in.width(); i++) {
    eq(m1.valVar(dff_in[i]), m2.valVar(dff_out[i]));
    eq(m1.defVar(dff_in[i]), m2.defVar(dff_out[i]));
  }

  // Inputs defined in both cycles.
  for (uint32_t i = 0; i < all_inputs.width(); i++) {
    solver.addClause({m1.defVar(all_inputs[i])});
    solver.addClause({m2.defVar(all_inputs[i])});
  }

  // Cycle 1: wr_en=1, rst_n=1 (no async reset).
  solver.addClause({m1.valVar(wr_en.asNet())});
  solver.addClause({m1.valVar(rst_n.asNet())});

  // Cycle 2 reads the entry that cycle 1 wrote.
  for (uint32_t i = 0; i < wr_idx.width(); i++) {
    eq(m1.valVar(wr_idx[i]), m2.valVar(rd_idx[i]));
  }

  // Look for a counter-example: rd_data either undefined or != wr_data.
  int diff = 0;
  for (uint32_t i = 0; i < rd_data.width(); i++) {
    int x = solver.encodeXor(m2.valVar(rd_data[i]), m1.valVar(wr_data[i]));
    int bit = solver.encodeOr(-m2.defVar(rd_data[i]), x);
    diff = (i == 0) ? bit : solver.encodeOr(diff, bit);
  }
  solver.addClause({diff});

  EXPECT_EQ(solver.solve(), syn::Solver::Unsat)
      << "wr_en=1 should make mem[wr_idx].data observable as wr_data on the "
         "next cycle";
}

// Regression test for unique case (1'b1) with non-constant case items.
// The SwitchHelper::branch() skip optimization must not fire when case
// item patterns contain non-constant nets.
TEST(ElabTest, UniqueCaseOneHot)
{
  auto result
      = syn::elaborateText(R"(
    module inner(
        input  logic clk,
        input  logic cs,
        input  logic we,
        output logic rd
    );
        assign rd = cs & we;
    endmodule

    module top (
        input  logic clk,
        input  logic sel_a,
        input  logic sel_b,
        input  logic val_a,
        input  logic val_b,
        output logic [1:0] rd
    );
        logic [1:0] cs;
        logic [1:0] we;

        always_comb begin
            unique case (1'b1)
                sel_a: begin
                    cs = 2'b01;
                    we = {1'b0, val_a};
                end
                sel_b: begin
                    cs = 2'b10;
                    we = {val_b, 1'b0};
                end
                default: begin
                    cs = 2'b00;
                    we = 2'b00;
                end
            endcase
        end

        for (genvar g = 0; g < 2; g++) begin : gen_inner
            inner u_inner (
                .clk (clk),
                .cs  (cs[g]),
                .we  (we[g]),
                .rd  (rd[g])
            );
        end
    endmodule
  )",
                           {"--top", "top", "--blackboxed-module", "inner"});
  ASSERT_TRUE(result) << "Elaboration failed";

  syn::Graph& g = *result;
  g.normalize();

  // After normalization, the graph must contain Mux instances for the
  // case branches.  Before the fix, the branch-skip optimization in
  // SwitchHelper::branch() would fire incorrectly for case(1'b1) with
  // non-constant items (sel_a, sel_b), producing constant-zero cs/we.
  EXPECT_GE(g.count<syn::Mux>(), 2)
      << "Expected Mux instances for unique case (1'b1) branches";

  // Verify the Other (blackboxed inner) instances receive non-constant
  // inputs on cs and we ports.
  int inner_count = 0;
  g.forEachInstance([&](const syn::Instance* inst) {
    auto* other = inst->try_as<syn::Other>();
    if (!other || other->cellType() != "inner") {
      return;
    }
    inner_count++;
    for (auto& port : other->ports()) {
      if (port.direction != syn::Other::Port::kInput || port.name == "clk") {
        continue;
      }
      bool all_const = true;
      for (uint32_t i = 0; i < port.value.width(); i++) {
        if (!port.value[i].isConst()) {
          all_const = false;
        }
      }
      EXPECT_FALSE(all_const)
          << "inner port " << port.name << " should not be all-constant";
    }
  });
  EXPECT_EQ(inner_count, 2) << "Expected two inner instances";
}

// Parameterized SAT-equivalence check: slang frontend vs golden IR.
namespace syn {

namespace {

class ElabSlangTest : public ::testing::TestWithParam<
                          std::pair<std::string_view, std::string_view>>
{
};

TEST_P(ElabSlangTest, MatchesGolden)
{
  const auto& [verilog, golden_ir] = GetParam();

  auto slang_g = elaborateText(std::string(verilog), {});
  ASSERT_TRUE(slang_g) << "Slang elaboration failed";
  slang_g->normalize();

  std::istringstream is{std::string(golden_ir)};
  std::unique_ptr<Graph> golden = Graph::parse(is);
  golden->normalize();

  // If the golden IR is blank (or parsed empty), dump the gate-side IR so
  // the test author can paste it in as the starting golden.
  if (golden->collectOutputs().empty()) {
    std::stringstream ss;
    slang_g->dump(ss);
    ADD_FAILURE() << "; empty gold side\n; gate side:\n" << ss.str();
    return;
  }

  equivalenceCheck(
      *golden, *slang_g, /*inputsDefined=*/true, /*allowRefinement=*/false);
}

INSTANTIATE_TEST_SUITE_P(Elab,
                         ElabSlangTest,
                         ::testing::ValuesIn(elabTestcases));

class ElabWithMacrosTest : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    Fixture::SetUp();
    readLiberty(getFilePath("_main/openroad/syn/test/macro_test_cells.lib"));
  }
};

TEST_F(ElabWithMacrosTest, BlackboxImport)
{
  // Check macro connections are correct even when Verilog blackbox
  // module does not match Liberty port order
  auto result = syn::elaborateText(R"(
    module top(
      input logic clk,
      input logic ce,
      input logic we,
      input logic [8:0] addr,
      input logic [7:0] wd,
      output logic [7:0] rd
    );
      fakeram_512x8 u_ram (
        .rd_out(rd),
        .addr_in(addr),
        .we_in(we),
        .wd_in(wd),
        .clk(clk),
        .ce_in(ce)
      );
    endmodule

    (* blackbox *)
    module fakeram_512x8 (
       output logic [7:0]    rd_out,
       input  logic [8:0]    addr_in,
       input  logic          we_in,
       input  logic [7:0]    wd_in,
       input  logic          clk,
       input  logic          ce_in
    );
    endmodule
  )",
                                   {"--top", "top"},
                                   getSta());
  ASSERT_TRUE(result) << "Elaboration failed";

  syn::Graph& g = *result;
  g.normalize();
  importTargets(g, getSta()->network(), getLogger());
  std::ostringstream os;
  g.dump(os);
  EXPECT_EQ(os.str(),
            R"(%3:0 = name "clk" 0 1 %9
%4:0 = name "ce" 0 1 %10
%5:0 = name "we" 0 1 %11
%6:0 = name "addr" 0 9 vector %12:9
%7:0 = name "wd" 0 8 vector %21:8
%8:0 = name "rd" 0 8 vector %30:8
%9:1 = input "clk"
%10:1 = input "ce"
%11:1 = input "we"
%12:9 = input "addr"
%21:8 = input "wd"
%29:0 = output "rd" %30:8
%30:8 = buf %38:8
%38:8 = target "fakeram_512x8" {
  input "clk" = %9
  %38:8 = output "rd_out"
  input "we_in" = %11
  input "ce_in" = %10
  input "addr_in" = %12:9
  input "wd_in" = %21:8
}
)");
}

}  // namespace

}  // namespace syn
