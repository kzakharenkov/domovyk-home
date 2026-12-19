// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef EXTCONCTROL
#define EXTCONCTROL
#include <Arduino.h>

struct ControlCommand {
  String device;
  String action;
};

bool sendRemoteCommand(const char* device, const char* action);
void processRemoteCommands();
bool QRemoteCommand(const char* device, const char* action);
#endif
