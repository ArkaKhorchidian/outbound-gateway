// QuickFIX wrapper, compiled as C++14 on its own: the distro's QuickFIX
// headers use dynamic exception specifications, which C++17 removed.
#include <quickfix/Message.h>
#include <quickfix/fix44/NewOrderSingle.h>

#include <string>

#include "quickfix_shim.hpp"

namespace {
FIX44::NewOrderSingle& nos() {
  static FIX44::NewOrderSingle m = [] {
    FIX44::NewOrderSingle n(FIX::ClOrdID("1"), FIX::Side(FIX::Side_BUY), FIX::TransactTime(),
                            FIX::OrdType(FIX::OrdType_LIMIT));
    n.getHeader().setField(FIX::SenderCompID("ARBENGINE"));
    n.getHeader().setField(FIX::TargetCompID("BROKER"));
    n.set(FIX::HandlInst('1'));
    n.set(FIX::Symbol("EQ1"));
    n.set(FIX::TimeInForce(FIX::TimeInForce_IMMEDIATE_OR_CANCEL));
    return n;
  }();
  return m;
}
}  // namespace

size_t qf_build_nos(int i) {
  FIX44::NewOrderSingle& n = nos();
  n.set(FIX::ClOrdID(std::to_string(1000000 + i)));
  n.set(FIX::OrderQty(100));
  n.set(FIX::Price(100.0 + (i % 100) / 10000.0));
  n.set(FIX::TransactTime());
  n.getHeader().setField(FIX::MsgSeqNum(i + 1));
  n.getHeader().setField(FIX::SendingTime());
  return n.toString().size();
}

bool qf_parse(const std::string& raw, std::string* clordid, double* price, int* qty, std::string* error) {
  try {
    FIX::Message m(raw, true);  // validates BodyLength and CheckSum
    *clordid = m.getField(11);
    *price = std::stod(m.getField(44));
    *qty = std::stoi(m.getField(38));
    return true;
  } catch (const std::exception& e) {
    *error = e.what();
    return false;
  }
}
