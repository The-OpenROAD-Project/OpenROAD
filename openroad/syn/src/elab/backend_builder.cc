// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

//
// syn IR backend for sv-elab
//

#include "backend_builder.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir.h"
#include "slang/ast/expressions/Operator.h"
#include "slang_frontend.h"
#include "syn/ir/Bundle.h"
#include "syn/ir/Const.h"
#include "syn/ir/ControlNet.h"
#include "syn/ir/Instance.h"
#include "syn/ir/Net.h"

namespace slang_frontend {

BackendGraphBuilder::BackendGraphBuilder()
{
  graph_ = std::make_unique<syn::Graph>();
}

std::unique_ptr<BackendGraphBuilder> BackendGraphBuilder::start_new_graph(
    std::string_view)
{
  return std::make_unique<BackendGraphBuilder>();
}

void BackendGraphBuilder::finalize()
{
}

std::string BackendGraphBuilder::new_id(const std::string& base)
{
  if (base.empty()) {
    return std::string("$") + std::to_string(next_id++);
  }
  return std::string("$") + base + "$" + std::to_string(next_id++);
}

syn::Bundle BackendGraphBuilder::toBundle(const ir::Value& v)
{
  return v.to_bundle();
}

ir::Value BackendGraphBuilder::fromBundle(const syn::Bundle& b)
{
  return ir::Value(b);
}

// ============================================================
// Unary operators
// ============================================================

ir::Value BackendGraphBuilder::Unop(ast::UnaryOperator op,
                                    ir::Value a,
                                    bool a_signed,
                                    uint64_t y_width)
{
  if (y_width == 0) {
    return ir::Value();
  }

  syn::Bundle ab = toBundle(a);

  auto& g = graph();

  switch (op) {
    case ast::UnaryOperator::Plus:
      // Identity; extend if needed
      if (y_width > a.size()) {
        if (a_signed) {
          return fromBundle(ab.signExtend(y_width));
        }
        return fromBundle(ab.zeroExtend(y_width));
      }
      return a;

    case ast::UnaryOperator::Minus: {
      // Two's complement negate: ~a + 1
      // Extend first, then negate
      syn::Bundle ext
          = a_signed ? ab.signExtend(y_width) : ab.zeroExtend(y_width);
      syn::Bundle inv = g.add<syn::Not>(ext);
      return fromBundle(
          g.add<syn::Adc>(inv, syn::Bundle::zero(y_width), syn::Net::one())
              .slice(0, y_width));
    }

    case ast::UnaryOperator::BitwiseNot: {
      syn::Bundle ext
          = a_signed ? ab.signExtend(y_width) : ab.zeroExtend(y_width);
      return fromBundle(g.add<syn::Not>(ext));
    }

    case ast::UnaryOperator::BitwiseAnd:
    case ast::UnaryOperator::BitwiseOr:
    case ast::UnaryOperator::BitwiseXor:
    case ast::UnaryOperator::BitwiseNand:
    case ast::UnaryOperator::BitwiseNor:
    case ast::UnaryOperator::BitwiseXnor: {
      // Reduction operators: reduce all bits to a single bit
      if (ab.width() == 0) {
        return ir::Value({Trit::S0});
      }

      syn::Net result = ab[0];
      for (uint32_t i = 1; i < ab.width(); i++) {
        syn::Bundle r1(result);
        syn::Bundle r2(ab[i]);
        switch (op) {
          case ast::UnaryOperator::BitwiseAnd:
          case ast::UnaryOperator::BitwiseNand:
            result = g.add<syn::And>(r1, r2)[0];
            break;
          case ast::UnaryOperator::BitwiseOr:
          case ast::UnaryOperator::BitwiseNor:
            result = g.add<syn::Or>(r1, r2)[0];
            break;
          case ast::UnaryOperator::BitwiseXor:
          case ast::UnaryOperator::BitwiseXnor:
            result = g.add<syn::Xor>(r1, r2)[0];
            break;
          default:
            break;
        }
      }

      // Negate for NAND/NOR/XNOR
      if (op == ast::UnaryOperator::BitwiseNand
          || op == ast::UnaryOperator::BitwiseNor
          || op == ast::UnaryOperator::BitwiseXnor) {
        result = g.add<syn::Not>(syn::Bundle(result))[0];
      }

      return fromBundle(syn::Bundle(result).zeroExtend(y_width));
    }

    case ast::UnaryOperator::LogicalNot: {
      // !empty == 1 (vacuous truth)
      if (ab.width() == 0) {
        ir::Value rv{Trit::S1};
        rv.extend_u0(y_width);
        return rv;
      }
      // Reduce to bool, then invert
      syn::Net any_set = ab[0];
      for (uint32_t i = 1; i < ab.width(); i++) {
        any_set = g.add<syn::Or>(syn::Bundle(any_set), syn::Bundle(ab[i]))[0];
      }
      syn::Net result = g.add<syn::Not>(syn::Bundle(any_set))[0];
      return fromBundle(syn::Bundle(result).zeroExtend(y_width));
    }

    default:
      syn::reportError(graph_->logger(), 70, "Unsupported unary operator");
  }
}

// ============================================================
// Binary operators
// ============================================================

ir::Value BackendGraphBuilder::Biop(ast::BinaryOperator op,
                                    ir::Value a,
                                    ir::Value b,
                                    bool a_signed,
                                    bool b_signed,
                                    uint64_t y_width)
{
  syn::Bundle ab = toBundle(a);
  syn::Bundle bb = toBundle(b);

  auto& g = graph();

  // Extend operands to common width for bitwise/arithmetic ops
  auto extend = [&](ir::Value& v, bool is_signed, uint64_t w) {
    if (v.size() < w) {
      if (is_signed) {
        v = fromBundle(toBundle(v).signExtend(w));
      } else {
        v = fromBundle(toBundle(v).zeroExtend(w));
      }
    }
  };

  switch (op) {
    case ast::BinaryOperator::BinaryAnd: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      return fromBundle(g.add<syn::And>(toBundle(a), toBundle(b)));
    }
    case ast::BinaryOperator::BinaryOr: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      return fromBundle(g.add<syn::Or>(toBundle(a), toBundle(b)));
    }
    case ast::BinaryOperator::BinaryXor: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      return fromBundle(g.add<syn::Xor>(toBundle(a), toBundle(b)));
    }
    case ast::BinaryOperator::BinaryXnor: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      syn::Bundle xor_result = g.add<syn::Xor>(toBundle(a), toBundle(b));
      return fromBundle(g.add<syn::Not>(xor_result));
    }

    case ast::BinaryOperator::Add: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      // Adc returns w+1 bits (sum + carry); slice to y_width
      syn::Bundle sum
          = g.add<syn::Adc>(toBundle(a), toBundle(b), syn::Net::zero());
      return fromBundle(sum.slice(0, y_width));
    }
    case ast::BinaryOperator::Subtract: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      // a - b = a + ~b + 1 (cin=1)
      syn::Bundle nb = g.add<syn::Not>(toBundle(b));
      syn::Bundle sum = g.add<syn::Adc>(toBundle(a), nb, syn::Net::one());
      return fromBundle(sum.slice(0, y_width));
    }
    case ast::BinaryOperator::Multiply: {
      uint64_t w = std::max({a.size(), b.size(), y_width});
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      ir::Value r = fromBundle(g.add<syn::Mul>(toBundle(a), toBundle(b)));
      if (r.size() > y_width) {
        r = r.extract(0, y_width);
      }
      return r;
    }
    case ast::BinaryOperator::Divide: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      if (a_signed || b_signed) {
        return fromBundle(g.add<syn::SDivTrunc>(toBundle(a), toBundle(b)));
      }
      return fromBundle(g.add<syn::UDiv>(toBundle(a), toBundle(b)));
    }
    case ast::BinaryOperator::Mod: {
      uint64_t w = y_width;
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      if (a_signed || b_signed) {
        return fromBundle(g.add<syn::SModTrunc>(toBundle(a), toBundle(b)));
      }
      return fromBundle(g.add<syn::UMod>(toBundle(a), toBundle(b)));
    }

    case ast::BinaryOperator::Equality:
    case ast::BinaryOperator::CaseEquality: {
      uint64_t w = std::max(a.size(), b.size());
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      syn::Bundle eq = g.add<syn::Eq>(toBundle(a), toBundle(b));
      return fromBundle(eq.zeroExtend(y_width));
    }
    case ast::BinaryOperator::Inequality:
    case ast::BinaryOperator::CaseInequality: {
      uint64_t w = std::max(a.size(), b.size());
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      syn::Bundle eq = g.add<syn::Eq>(toBundle(a), toBundle(b));
      syn::Bundle neq = g.add<syn::Not>(eq);
      return fromBundle(neq.zeroExtend(y_width));
    }

    case ast::BinaryOperator::LessThan: {
      uint64_t w = std::max(a.size(), b.size());
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      syn::Bundle lt = (a_signed && b_signed)
                           ? g.add<syn::SLt>(toBundle(a), toBundle(b))
                           : g.add<syn::ULt>(toBundle(a), toBundle(b));
      return fromBundle(lt.zeroExtend(y_width));
    }
    case ast::BinaryOperator::LessThanEqual: {
      // a <= b is !(b < a)
      uint64_t w = std::max(a.size(), b.size());
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      syn::Bundle gt = (a_signed && b_signed)
                           ? g.add<syn::SLt>(toBundle(b), toBundle(a))
                           : g.add<syn::ULt>(toBundle(b), toBundle(a));
      syn::Bundle ngt = g.add<syn::Not>(gt);
      return fromBundle(ngt.zeroExtend(y_width));
    }
    case ast::BinaryOperator::GreaterThan: {
      // a > b is b < a
      uint64_t w = std::max(a.size(), b.size());
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      syn::Bundle gt = (a_signed && b_signed)
                           ? g.add<syn::SLt>(toBundle(b), toBundle(a))
                           : g.add<syn::ULt>(toBundle(b), toBundle(a));
      return fromBundle(gt.zeroExtend(y_width));
    }
    case ast::BinaryOperator::GreaterThanEqual: {
      // a >= b is !(a < b)
      uint64_t w = std::max(a.size(), b.size());
      extend(a, a_signed, w);
      extend(b, b_signed, w);
      syn::Bundle lt = (a_signed && b_signed)
                           ? g.add<syn::SLt>(toBundle(a), toBundle(b))
                           : g.add<syn::ULt>(toBundle(a), toBundle(b));
      syn::Bundle nlt = g.add<syn::Not>(lt);
      return fromBundle(nlt.zeroExtend(y_width));
    }

    case ast::BinaryOperator::LogicalAnd: {
      // Reduce both to bool, then AND
      syn::Net a_bool = ir::Net(a[0]).raw_;
      for (uint64_t i = 1; i < a.size(); i++) {
        a_bool = g.add<syn::Or>(syn::Bundle(a_bool),
                                syn::Bundle(ir::Net(a[i]).raw_))[0];
      }
      syn::Net b_bool = ir::Net(b[0]).raw_;
      for (uint64_t i = 1; i < b.size(); i++) {
        b_bool = g.add<syn::Or>(syn::Bundle(b_bool),
                                syn::Bundle(ir::Net(b[i]).raw_))[0];
      }
      syn::Bundle result
          = g.add<syn::And>(syn::Bundle(a_bool), syn::Bundle(b_bool));
      return fromBundle(result.zeroExtend(y_width));
    }
    case ast::BinaryOperator::LogicalOr: {
      syn::Net a_bool = ir::Net(a[0]).raw_;
      for (uint64_t i = 1; i < a.size(); i++) {
        a_bool = g.add<syn::Or>(syn::Bundle(a_bool),
                                syn::Bundle(ir::Net(a[i]).raw_))[0];
      }
      syn::Net b_bool = ir::Net(b[0]).raw_;
      for (uint64_t i = 1; i < b.size(); i++) {
        b_bool = g.add<syn::Or>(syn::Bundle(b_bool),
                                syn::Bundle(ir::Net(b[i]).raw_))[0];
      }
      syn::Bundle result
          = g.add<syn::Or>(syn::Bundle(a_bool), syn::Bundle(b_bool));
      return fromBundle(result.zeroExtend(y_width));
    }

    case ast::BinaryOperator::LogicalShiftLeft: {
      extend(a, a_signed, y_width);
      return fromBundle(g.add<syn::Shl>(toBundle(a), toBundle(b), 1));
    }
    case ast::BinaryOperator::LogicalShiftRight: {
      extend(a, a_signed, y_width);
      return fromBundle(g.add<syn::UShr>(toBundle(a), toBundle(b), 1));
    }
    case ast::BinaryOperator::ArithmeticShiftLeft: {
      extend(a, a_signed, y_width);
      return fromBundle(g.add<syn::Shl>(toBundle(a), toBundle(b), 1));
    }
    case ast::BinaryOperator::ArithmeticShiftRight: {
      extend(a, a_signed, y_width);
      if (a_signed) {
        return fromBundle(g.add<syn::SShr>(toBundle(a), toBundle(b), 1));
      }
      return fromBundle(g.add<syn::UShr>(toBundle(a), toBundle(b), 1));
    }

    default:
      syn::reportError(graph_->logger(), 71, "Unsupported binary operator");
  }
}

// ============================================================
// Mux / shift / demux
// ============================================================

ir::Value BackendGraphBuilder::Mux(ir::Value a, ir::Value b, ir::Net s)
{
  // Elaborator convention: s=0 selects a, s=1 selects b.
  // Instance convention: sel=1 selects a, sel=0 selects b.
  // Swap a/b to reconcile.
  return fromBundle(graph().add<syn::Mux>(s.raw_, toBundle(b), toBundle(a)));
}

namespace {

// Reverse the bit order: result[i] = b[b.width() - 1 - i].
syn::Bundle reverseBits(const syn::Bundle& b)
{
  std::vector<syn::Net> nets;
  nets.reserve(b.width());
  for (uint32_t i = 0; i < b.width(); i++) {
    nets.push_back(b[b.width() - 1 - i]);
  }
  return syn::Bundle::fromVec(std::move(nets));
}

// Implement the elab frontend Shift/Shiftx contract: shift `a` by `s`,
// interpreting `s` as signed when `s_signed` is set (negative amounts shift
// left), pad vacated bits with zero or undef (fill_x), and return the low
// result_width bits.
syn::Bundle shiftImpl(syn::Graph& g,
                      syn::Bundle ab,
                      syn::Bundle sb,
                      bool s_signed,
                      uint32_t result_width,
                      bool fill_x)
{
  if (result_width == 0) {
    return syn::Bundle();
  }

  const uint32_t pad_width = std::max(result_width, ab.width());
  if (pad_width > ab.width()) {
    ab = ab.concat(fill_x ? syn::Bundle::undef(pad_width - ab.width())
                          : syn::Bundle::zero(pad_width - ab.width()));
  }

  auto shiftRight = [&](syn::Bundle input, syn::Bundle amount) {
    if (fill_x) {
      return syn::Bundle(
          g.add<syn::XShr>(std::move(input), std::move(amount), 1));
    }
    return syn::Bundle(
        g.add<syn::UShr>(std::move(input), std::move(amount), 1));
  };

  // Unsigned amount or a signed amount known to be non-negative.
  if (!s_signed || sb.empty() || sb.msb() == syn::Net::zero()) {
    return shiftRight(std::move(ab), std::move(sb)).slice(0, result_width);
  }

  // Signed amount. A negative amount -m shifts left by m, which equals a
  // right shift of the bit-reversed input followed by a bit reversal.
  const uint32_t amount_width = sb.width();
  syn::Bundle inverted = g.add<syn::Not>(sb);
  syn::Bundle magnitude
      = syn::Bundle(g.add<syn::Adc>(inverted,
                                    syn::Bundle::zero(amount_width),
                                    syn::Net::one()))
            .slice(0, amount_width);

  auto shiftLeft = [&](const syn::Bundle& input,
                       const syn::Bundle& amount) -> syn::Bundle {
    return reverseBits(shiftRight(reverseBits(input), amount))
        .slice(0, result_width);
  };

  if (sb.msb() == syn::Net::one()) {
    // Signed amount known to be negative.
    return shiftLeft(ab, magnitude);
  }

  // Signed amount with a dynamic sign bit: mux the left and right shift.
  syn::Bundle left = shiftLeft(ab, magnitude);
  syn::Bundle right = shiftRight(ab, sb).slice(0, result_width);
  return syn::Bundle(g.add<syn::Mux>(sb.msb(), left, right));
}

}  // namespace

ir::Value BackendGraphBuilder::Shift(ir::Value a,
                                     ir::Value s,
                                     bool s_signed,
                                     uint64_t result_width)
{
  return fromBundle(shiftImpl(graph(),
                              toBundle(a),
                              toBundle(s),
                              s_signed,
                              static_cast<uint32_t>(result_width),
                              /* fill_x= */ false));
}

ir::Value BackendGraphBuilder::Shiftx(ir::Value a,
                                      ir::Value s,
                                      bool s_signed,
                                      uint64_t result_width)
{
  return fromBundle(shiftImpl(graph(),
                              toBundle(a),
                              toBundle(s),
                              s_signed,
                              static_cast<uint32_t>(result_width),
                              /* fill_x= */ true));
}

ir::Value BackendGraphBuilder::Demux(ir::Value a, ir::Value s)
{
  auto& g = graph();
  uint64_t out_width = a.size() << s.size();
  return fromBundle(g.add<syn::Shl>(
      toBundle(a).zeroExtend(out_width), toBundle(s), a.size()));
}

ir::Value BackendGraphBuilder::Bwmux(ir::Value a, ir::Value b, ir::Value s)
{
  ir::Value result;
  result.reserve(a.size());
  for (uint64_t base = 0; base < a.size();) {
    uint64_t width = 1;
    while (base + width < s.size() && s[base + width] == s[base]) {
      width++;
    }
    result.append(Mux(a.extract(base, width), b.extract(base, width), s[base]));
    base += width;
  }
  return result;
}

ir::Value BackendGraphBuilder::Bmux(ir::Value a, ir::Value s)
{
  assert(a.size() % (1 << s.size()) == 0);
  assert(a.size() >= 1ull << s.size());

  uint64_t width = a.size() >> s.size();
  auto& g = graph();

  // Bmux(a, s) selects the width-bit slice at offset s*width.
  // This is equivalent to (a >> (s * width))[width-1:0], implemented
  // as a barrel shifter via UShr with stride=width.
  syn::Bundle ab = toBundle(a);
  syn::Bundle sb = toBundle(s);
  syn::Bundle result = g.add<syn::UShr>(ab, sb, (uint32_t) width);
  return fromBundle(result.slice(0, width));
}

// ============================================================
// Placeholder signals and connections
// ============================================================

ir::Value BackendGraphBuilder::add_placeholder_signal(
    uint64_t width,
    std::string_view name_suggestion,
    bool public_name)
{
  auto& g = graph();
  ir::Value sig = fromBundle(g.add<syn::Buffer>(syn::Bundle::undef(width)));
  if (public_name && !name_suggestion.empty()) {
    g.add<syn::Name>(std::string(name_suggestion), toBundle(sig));
  }
  return sig;
}

void BackendGraphBuilder::add_input(std::string_view name, ir::Value signal)
{
  auto& g = graph();
  syn::Bundle input = g.add<syn::Input>(std::string(name), signal.size());
  connect(std::move(signal), fromBundle(input));
}

void BackendGraphBuilder::add_output(std::string_view name, ir::Value signal)
{
  auto& g = graph();
  g.add<syn::Output>(std::string(name), toBundle(signal));
}

void BackendGraphBuilder::add_instance(std::string_view,
                                       std::vector<PortConnection>)
{
  syn::reportError(
      graph_->logger(),
      97,
      "Hierarchical (non-dissolved) module instantiation not supported");
}

void BackendGraphBuilder::connect(ir::Value target, ir::Value source)
{
  auto& g = graph();
  assert(target.size() == source.size());
  for (uint64_t i = 0; i < target.size(); i++) {
    syn::Net target_net = ir::Net(target[i]).raw_;
    auto [inst, offset] = g.resolve(target_net);
    assert(inst->is<syn::Buffer>());
    inst->as<syn::Buffer>()->setA(offset, ir::Net(source[i]).raw_);
  }
}

void BackendGraphBuilder::set_initialization(ir::Value, TritVector)
{
}

// ============================================================
// Sequential elements
// ============================================================

void BackendGraphBuilder::add_dff(std::string_view,
                                  const ir::Net clk,
                                  const ir::Value& d,
                                  const ir::Value& q,
                                  bool clk_polarity)
{
  auto& g = graph();
  syn::Net clk_net = clk.raw_;
  syn::Bundle db = toBundle(d);
  uint32_t w = db.width();
  auto clk_cn = clk_polarity ? syn::ControlNet::pos(clk_net)
                             : syn::ControlNet::neg(clk_net);
  syn::Bundle dff_out = g.add<syn::Dff>(db,
                                        clk_cn,
                                        syn::ControlNet::zero(),
                                        syn::ControlNet::zero(),
                                        syn::ControlNet::one(),
                                        syn::Const::undef(w),
                                        syn::Const::undef(w),
                                        syn::Const::undef(w));
  connect(q, fromBundle(dff_out));
}

void BackendGraphBuilder::add_dffe(std::string_view,
                                   const ir::Net clk,
                                   const ir::Net en,
                                   const ir::Value& d,
                                   const ir::Value& q,
                                   bool clk_polarity,
                                   bool en_polarity)
{
  auto& g = graph();
  syn::Net clk_net = clk.raw_;
  syn::Net en_net = en.raw_;
  syn::Bundle db = toBundle(d);
  uint32_t w = db.width();

  auto clk_cn = clk_polarity ? syn::ControlNet::pos(clk_net)
                             : syn::ControlNet::neg(clk_net);
  auto en_cn = en_polarity ? syn::ControlNet::pos(en_net)
                           : syn::ControlNet::neg(en_net);

  syn::Bundle dff_out = g.add<syn::Dff>(db,
                                        clk_cn,
                                        syn::ControlNet::zero(),
                                        syn::ControlNet::zero(),
                                        en_cn,
                                        syn::Const::undef(w),
                                        syn::Const::undef(w),
                                        syn::Const::undef(w));
  connect(q, fromBundle(dff_out));
}

void BackendGraphBuilder::add_aldff(std::string_view,
                                    const ir::Net clk,
                                    const ir::Net aload,
                                    const ir::Value& d,
                                    const ir::Value& q,
                                    const ir::Value& ad,
                                    bool clk_polarity,
                                    bool aload_polarity)
{
  auto& g = graph();
  syn::Net clk_net = clk.raw_;
  syn::Net aload_net = aload.raw_;
  syn::Bundle db = toBundle(d);
  uint32_t w = db.width();

  auto clk_cn = clk_polarity ? syn::ControlNet::pos(clk_net)
                             : syn::ControlNet::neg(clk_net);
  auto clear_cn = aload_polarity ? syn::ControlNet::pos(aload_net)
                                 : syn::ControlNet::neg(aload_net);

  if (!ad.is_fully_const()) {
    syn::reportError(graph_->logger(),
                     91,
                     "Flops with non-constant asynchronous load unsupported");
  }

  syn::Bundle dff_out = g.add<syn::Dff>(db,
                                        clk_cn,
                                        clear_cn,
                                        syn::ControlNet::zero(),
                                        syn::ControlNet::one(),
                                        syn::Const::undef(w),
                                        syn::Const::undef(w),
                                        toBundle(ad).toConst());
  connect(q, fromBundle(dff_out));
}

void BackendGraphBuilder::add_aldffe(std::string_view,
                                     const ir::Net clk,
                                     const ir::Net en,
                                     const ir::Net aload,
                                     const ir::Value& d,
                                     const ir::Value& q,
                                     const ir::Value& ad,
                                     bool clk_polarity,
                                     bool en_polarity,
                                     bool aload_polarity)
{
  auto& g = graph();
  syn::Net clk_net = clk.raw_;
  syn::Net en_net = en.raw_;
  syn::Net aload_net = aload.raw_;
  syn::Bundle db = toBundle(d);
  uint32_t w = db.width();

  auto clk_cn = clk_polarity ? syn::ControlNet::pos(clk_net)
                             : syn::ControlNet::neg(clk_net);
  auto clear_cn = aload_polarity ? syn::ControlNet::pos(aload_net)
                                 : syn::ControlNet::neg(aload_net);
  auto en_cn = en_polarity ? syn::ControlNet::pos(en_net)
                           : syn::ControlNet::neg(en_net);

  if (!ad.is_fully_const()) {
    syn::reportError(graph_->logger(),
                     91,
                     "Flops with non-constant asynchronous load unsupported");
  }

  syn::Bundle dff_out = g.add<syn::Dff>(db,
                                        clk_cn,
                                        clear_cn,
                                        syn::ControlNet::zero(),
                                        en_cn,
                                        syn::Const::undef(w),
                                        syn::Const::undef(w),
                                        toBundle(ad).toConst());
  connect(q, fromBundle(dff_out));
}

void BackendGraphBuilder::add_dffsre(std::string_view,
                                     const ir::Net,
                                     const ir::Net,
                                     const ir::Net,
                                     const ir::Net,
                                     const ir::Value&,
                                     const ir::Value&,
                                     bool,
                                     bool,
                                     bool,
                                     bool)
{
  syn::reportError(graph_->logger(),
                   96,
                   "Flops with asynchronous set/reset are unsupported");
}

void BackendGraphBuilder::add_dual_edge_aldff(const std::string&,
                                              ir::Net clk,
                                              ir::Net aload,
                                              const ir::Value& d,
                                              const ir::Value& q,
                                              const ir::Value& ad,
                                              bool aload_polarity)
{
  syn::reportError(graph_->logger(),
                   72,
                   "Flops with a dual-edge asynchronous load are unsupported");
}

void BackendGraphBuilder::instantiate_blackbox(std::string_view cell_type,
                                               std::string_view,
                                               std::span<PortConnection> ports,
                                               std::span<ParameterValue>)
{
  auto& g = graph();
  std::vector<syn::Other::Port> syn_ports;
  syn_ports.reserve(ports.size());
  for (auto& pc : ports) {
    syn::Other::Port::Direction dir = syn::Other::Port::kInput;
    uint32_t port_width = pc.value.size();
    syn::Bundle val;

    switch (pc.direction) {
      case PortConnection::kInput:
        dir = syn::Other::Port::kInput;
        val = toBundle(pc.value);
        break;
      case PortConnection::kOutput:
        dir = syn::Other::Port::kOutput;
        break;
      case PortConnection::kInOut:
        dir = syn::Other::Port::kInOut;
        val = toBundle(pc.value);
        break;
    }
    syn::Other::Port port;
    port.name = std::string(pc.name);
    port.direction = dir;
    port.width = port_width;
    port.value = std::move(val);
    syn_ports.push_back(std::move(port));
  }

  // Create the Other instance.
  syn::Bundle instance_outputs
      = g.add<syn::Other>(std::string(cell_type), std::move(syn_ports));

  // Connect output port placeholders to the instance's output nets.
  uint32_t out_offset = 0;
  for (auto& port : ports) {
    if (port.direction == PortConnection::kOutput) {
      uint32_t w = port.value.size();
      ir::Value out_slice = fromBundle(instance_outputs.slice(out_offset, w));
      connect(port.value, std::move(out_slice));
      out_offset += w;
    }
  }
}

ir::Memory* BackendGraphBuilder::add_memory(std::string_view,
                                            uint64_t,
                                            slang::ConstantRange)
{
  syn::reportError(graph_->logger(), 92, "Memories are unsupported");
}

void BackendGraphBuilder::add_read_port(ir::Memory*, ir::Value, ir::Value)
{
  syn::reportError(graph_->logger(), 93, "Memories are unsupported");
}

ir::WritePort* BackendGraphBuilder::add_write_port(ir::Memory*,
                                                   std::span<ir::WritePort*>,
                                                   bool,
                                                   bool,
                                                   ir::Net,
                                                   const ir::Value&,
                                                   const ir::Value&,
                                                   const ir::Value&)
{
  syn::reportError(graph_->logger(), 94, "Memories are unsupported");
}

void BackendGraphBuilder::add_memory_init(ir::Memory*,
                                          uint64_t,
                                          bool,
                                          TritVector)
{
  syn::reportError(graph_->logger(), 95, "Memories are unsupported");
}

void transfer_attrs(NetlistContext&, const ast::Symbol&, AttributeGuard&)
{
}

void transfer_attrs(NetlistContext&, const ast::Statement&, AttributeGuard&)
{
}

void transfer_attrs(NetlistContext&, const ast::Expression&, AttributeGuard&)
{
}

}  // namespace slang_frontend
