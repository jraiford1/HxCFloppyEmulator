/*
//
// Copyright (C) 2026 contributors to the jraiford1/HxCFloppyEmulator fork
//
// This file is part of HxCFloppyEmulator.
//
// HxCFloppyEmulator is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by the
// Free Software Foundation, either version 3 of the License, or (at your
// option) any later version.
//
// HxCFloppyEmulator is distributed in the hope that it will be useful, but
// WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
// or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
// for more details.
//
// You should have received a copy of the GNU General Public License along
// with HxCFloppyEmulator. If not, see <https://www.gnu.org/licenses/>.
//
*/
///////////////////////////////////////////////////////////////////////////////////
// File : control_server.h
// Contains: Local control API (HTTP on 127.0.0.1) so a local client can drive
//           the track analyzer. Read only: no route reaches a drive, the USB
//           emulator, or writes a disk image. Added in the jraiford1 fork.
///////////////////////////////////////////////////////////////////////////////////

#ifndef HXC_CONTROL_SERVER_H
#define HXC_CONTROL_SERVER_H

// Starts the control server if HXC_CONTROL_PORT and HXC_CONTROL_TOKEN are set
// in the environment. Does nothing otherwise. Returns 0 if started (or not
// requested), -1 on error.
int control_server_start(void * main_window);

#endif
