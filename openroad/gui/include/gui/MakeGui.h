// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "tcl.h"
#include "utl/Logger.h"

namespace gui {

// There is no make/delete GUI as it is created at startup and can't
// be deleted.

// Registers the gui:: Tcl commands in interp; binds the GUI singleton to
// db, sta, and logger only when bind_gui is set.
void initGui(Tcl_Interp* interp,
             odb::dbDatabase* db,
             sta::dbSta* sta,
             utl::Logger* logger,
             bool bind_gui = true);

}  // namespace gui
