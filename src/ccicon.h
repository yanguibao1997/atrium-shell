// Software-rasterised glyphs for the control centre.
//
// The GL side only knows glass, rounded plates and text; the control centre's
// marks (the Wi-Fi fan, the Bluetooth rune, the battery ring, the speaker and
// its waves, the sun and moon of the switches) are drawn here on the CPU into
// small premultiplied RGBA images, uploaded once per key and drawn as textured
// quads. Everything is written in a unit box and scaled, so one raster size
// serves every drawn size.
#pragma once

#include "text.h"

#include <string>

namespace atrium {

// `key` is "<name>[:<param>[:<param>]]":
//   wifi:<bars 0..3>          the three-step fan
//   bt                        the Bluetooth rune
//   battery:<pct>             the ring, swept from 12 o'clock
//   spk:<level 0..3>          speaker + 0..3 waves
//   spk-mute                  speaker + slash
//   sun, moon                 the switches' marks
//   chev-left, chev-right     the subpage chevrons
//   refresh, lock, check      the Wi-Fi rows, the default output's tick
//   stage                     Stage Manager's layered tiles
// A missing key or param is drawn as best it can; unknown names draw nothing.
TextImage CcIcon(const std::string& key, int sizePx);

} // namespace atrium
