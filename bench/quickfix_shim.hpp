#pragma once
#include <cstddef>
#include <string>

// Builds a NewOrderSingle with QuickFIX, reusing one message object and
// setting only the fields that change. Returns the message size.
size_t qf_build_nos(int i);

// Parses with QuickFIX's validation on. Returns false (and the reason) if
// QuickFIX rejects the message.
bool qf_parse(const std::string& raw, std::string* clordid, double* price, int* qty, std::string* error);
