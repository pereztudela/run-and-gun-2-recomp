// license:BSD-3-Clause
// copyright-holders:Olivier Galibert
// TMS57002 "DASP": las operaciones del DSP, adaptadas de MAME
// (src/devices/cpu/tms57002/tmsops.cpp). Van aparte para no cargar la memoria
// del optimizador.
#include "tms57002.h"

#include <algorithm>

namespace cps2recomp {

#define CINTRP
#include "tms57002_gen.hxx"
#undef CINTRP

} // namespace cps2recomp
