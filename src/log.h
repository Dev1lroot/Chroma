// SPDX-License-Identifier: AGPL-3.0-or-later
// Chroma - the running log: what the program says (qDebug .. qCritical, with the
// time), what the user does (tools, undo steps, files) and, when it crashes, the
// signal and a backtrace. One file a run in <app data>/logs (the last 10 kept),
// written line by line so nothing is lost when the program dies; stderr too.
// The same file is shared by the ecosystem's Qt apps (a copy of Forma's src/app/Log).
#pragma once

#include <QString>

namespace Log {

// Call once, before the QApplication (QCoreApplication's organisation and application names set).
void start();
// The run ended as it should (written as the last line; a log without it was a crash or a kill).
void finish();
QString file();     // this run's log
QString folder();   // where the logs are
// The run before this one did not end cleanly: its log (empty when it did).
QString crashedRun();

} // namespace Log
