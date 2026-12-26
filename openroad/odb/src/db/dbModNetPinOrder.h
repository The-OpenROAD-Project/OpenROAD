// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "dbBTerm.h"
#include "dbBlock.h"
#include "dbITerm.h"
#include "dbModNet.h"
#include "dbTable.h"
#include "odb/dbId.h"

namespace odb {

// A pin is in two lists: the one of its flat net and the one of its
// hierarchical net.  The hierarchical net lists its pins in the order that
// the flat net lists them, so that a walk over the pins of a net gives the
// same sequence whether or not the net has a hierarchical net.  The flat
// list is the reference: a pin goes to its head when it is connected.  The
// functions here put a pin at the matching place in the hierarchical list.
//
// Links names the fields of one kind of pin.

struct ITermPinLinks
{
  using Term = _dbITerm;
  static auto& table(_dbBlock& block) { return *block.iterm_tbl_; }
  static dbId<_dbITerm>& flatNext(_dbITerm& term)
  {
    return term.next_net_iterm_;
  }
  static dbId<_dbITerm>& flatPrev(_dbITerm& term)
  {
    return term.prev_net_iterm_;
  }
  static dbId<_dbITerm>& hierNext(_dbITerm& term)
  {
    return term.next_modnet_iterm_;
  }
  static dbId<_dbITerm>& hierPrev(_dbITerm& term)
  {
    return term.prev_modnet_iterm_;
  }
  static dbId<_dbITerm>& hierHead(_dbModNet& mod_net)
  {
    return mod_net.iterms_;
  }
};

struct BTermPinLinks
{
  using Term = _dbBTerm;
  static auto& table(_dbBlock& block) { return *block.bterm_tbl_; }
  static dbId<_dbBTerm>& flatNext(_dbBTerm& term) { return term.next_bterm_; }
  static dbId<_dbBTerm>& flatPrev(_dbBTerm& term) { return term.prev_bterm_; }
  static dbId<_dbBTerm>& hierNext(_dbBTerm& term)
  {
    return term.next_modnet_bterm_;
  }
  static dbId<_dbBTerm>& hierPrev(_dbBTerm& term)
  {
    return term.prev_modnet_bterm_;
  }
  static dbId<_dbBTerm>& hierHead(_dbModNet& mod_net)
  {
    return mod_net.bterms_;
  }
};

// Puts term, which is in no hierarchical list, into the list of mod_net at
// the place its flat net gives it.  term.mnet_ is not changed.
template <typename Links>
void linkToModNetInFlatOrder(typename Links::Term& term,
                             _dbModNet& mod_net,
                             _dbBlock& block);

// Moves term to the head of the list of mod_net, which it is in.  This is its
// place after it has gone to the head of the list of its flat net.
template <typename Links>
void moveToModNetHead(typename Links::Term& term,
                      _dbModNet& mod_net,
                      _dbBlock& block);

// Puts the hierarchical lists back in flat order after the flat list that
// starts at flat_head has been reordered as a whole.
template <typename Links>
void relinkModNetsInFlatOrder(dbId<typename Links::Term> flat_head,
                              _dbBlock& block);

////////////////////////////////////////////////////////////////

namespace pin_order {

template <typename Links>
void linkAtHead(typename Links::Term& term, _dbModNet& mod_net, _dbBlock& block)
{
  dbId<typename Links::Term>& head = Links::hierHead(mod_net);
  Links::hierNext(term) = head;
  Links::hierPrev(term) = 0;
  if (head != 0) {
    Links::hierPrev(*Links::table(block).getPtr(head)) = term.getOID();
  }
  head = term.getOID();
}

template <typename Links>
void linkBefore(typename Links::Term& term,
                typename Links::Term& successor,
                _dbModNet& mod_net,
                _dbBlock& block)
{
  const dbId<typename Links::Term> predecessor = Links::hierPrev(successor);
  Links::hierNext(term) = successor.getOID();
  Links::hierPrev(term) = predecessor;
  Links::hierPrev(successor) = term.getOID();
  if (predecessor != 0) {
    Links::hierNext(*Links::table(block).getPtr(predecessor)) = term.getOID();
  } else {
    Links::hierHead(mod_net) = term.getOID();
  }
}

template <typename Links>
void linkAfter(typename Links::Term& term,
               typename Links::Term& predecessor,
               _dbBlock& block)
{
  const dbId<typename Links::Term> successor = Links::hierNext(predecessor);
  Links::hierPrev(term) = predecessor.getOID();
  Links::hierNext(term) = successor;
  Links::hierNext(predecessor) = term.getOID();
  if (successor != 0) {
    Links::hierPrev(*Links::table(block).getPtr(successor)) = term.getOID();
  }
}

}  // namespace pin_order

template <typename Links>
void linkToModNetInFlatOrder(typename Links::Term& term,
                             _dbModNet& mod_net,
                             _dbBlock& block)
{
  using Term = typename Links::Term;
  // The usual case: term has just gone to the head of its flat list, or has
  // no flat net.
  if (term.net_ == 0 || Links::flatPrev(term) == 0) {
    pin_order::linkAtHead<Links>(term, mod_net, block);
    return;
  }
  auto& table = Links::table(block);
  const dbId<_dbModNet> mod_net_id = mod_net.getOID();

  // The pins of the flat net after and before term, and the pins of mod_net,
  // are walked one step at a time each.  The first neighbor in the flat list
  // that is in mod_net gives the place.  When no pin of mod_net is in the
  // flat net, the walk over mod_net ends the search after as many steps as
  // mod_net has pins, however long the flat list is.
  dbId<Term> after = Links::flatNext(term);
  dbId<Term> before = Links::flatPrev(term);
  dbId<Term> unseen = Links::hierHead(mod_net);
  while ((after != 0 || before != 0) && unseen != 0) {
    if (after != 0) {
      Term& successor = *table.getPtr(after);
      if (successor.mnet_ == mod_net_id) {
        pin_order::linkBefore<Links>(term, successor, mod_net, block);
        return;
      }
      after = Links::flatNext(successor);
    }
    if (before != 0) {
      Term& predecessor = *table.getPtr(before);
      if (predecessor.mnet_ == mod_net_id) {
        pin_order::linkAfter<Links>(term, predecessor, block);
        return;
      }
      before = Links::flatPrev(predecessor);
    }
    // A pin of mod_net in the flat net of term means there is a neighbor to
    // find, so the walk over mod_net stops there.
    Term& member = *table.getPtr(unseen);
    if (member.net_ != term.net_) {
      unseen = Links::hierNext(member);
    }
  }
  pin_order::linkAtHead<Links>(term, mod_net, block);
}

template <typename Links>
void moveToModNetHead(typename Links::Term& term,
                      _dbModNet& mod_net,
                      _dbBlock& block)
{
  using Term = typename Links::Term;
  const dbId<Term> predecessor = Links::hierPrev(term);
  if (predecessor == 0) {
    return;
  }
  auto& table = Links::table(block);
  const dbId<Term> successor = Links::hierNext(term);
  Links::hierNext(*table.getPtr(predecessor)) = successor;
  if (successor != 0) {
    Links::hierPrev(*table.getPtr(successor)) = predecessor;
  }
  pin_order::linkAtHead<Links>(term, mod_net, block);
}

template <typename Links>
void relinkModNetsInFlatOrder(dbId<typename Links::Term> flat_head,
                              _dbBlock& block)
{
  using Term = typename Links::Term;
  auto& table = Links::table(block);
  dbId<Term> flat_tail;
  for (dbId<Term> id = flat_head; id != 0;) {
    flat_tail = id;
    id = Links::flatNext(*table.getPtr(id));
  }
  // From last to first, each pin goes to the head of its hierarchical list,
  // which leaves the pins of the flat net there in flat order.
  for (dbId<Term> id = flat_tail; id != 0;) {
    Term& term = *table.getPtr(id);
    if (term.mnet_ != 0) {
      moveToModNetHead<Links>(
          term, *block.modnet_tbl_->getPtr(term.mnet_), block);
    }
    id = Links::flatPrev(term);
  }
}

}  // namespace odb
