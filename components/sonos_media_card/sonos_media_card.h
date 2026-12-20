#pragma once
#include "esphome/core/component.h"
#include "esphome/core/log.h"
#include "esphome/components/smart_display/plugin_api.h"

namespace esphome::sonos_media_card {

// The plugin: a tile "player" and the card "player" that a tap on the tile opens.
class SonosMediaCard : public Component, public tessera::Plugin {
 public:
  void setup() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::LATE; }
};

}  // namespace esphome::sonos_media_card
