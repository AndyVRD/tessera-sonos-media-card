#include "sonos_media_card.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace esphome::sonos_media_card {

static const char *const TAG = "sonos_media_card";

using tessera::Font;
using tessera::Tone;
using tessera::Wish;
namespace ui = tessera::ui;

// Home Assistant's MediaPlayerEntityFeature bits.
namespace feature {
constexpr uint32_t PAUSE = 1, SEEK = 2, VOLUME_SET = 4, VOLUME_MUTE = 8, PREVIOUS = 16, NEXT = 32,
                   VOLUME_STEP = 1024, PLAY = 16384, SHUFFLE_SET = 32768, REPEAT_SET = 262144;
}

// Codepoints of Tessera's icon set.
namespace glyph {
constexpr uint32_t SPEAKER = 0xF04C3, PLAY = 0xF040A, PAUSE = 0xF03E4, NEXT = 0xF04AD, PREVIOUS = 0xF04AE,
                   VOLUME_UP = 0xF075D, VOLUME_DOWN = 0xF075E, VOLUME_MUTED = 0xF075F, SHUFFLE = 0xF049F,
                   REPEAT = 0xF0456, REPEAT_ONCE = 0xF0458, FAVORITES = 0xF0CB8;
}

constexpr size_t MAX_FAVORITES = 40;
constexpr uint32_t SEEK_HOLD_MS = 6000;
constexpr uint32_t COVER_RETRY_MS = 1500;
// The blue of the picture's place: the same card colour the waste plugin uses.
constexpr tessera::CardColor CELL_BLUE = tessera::CardColor::BLUE;

enum class Role : uint8_t {
  SHUFFLE, PREVIOUS, PLAY, NEXT, REPEAT, VOLUME_DOWN, VOLUME_UP, FAVORITES, NONE
};

enum class Controls : uint8_t { PLAYBACK, VOLUME, NONE };
enum class Display : uint8_t { STATUS, COVER };

struct Box {
  int x = 0, y = 0, w = 0, h = 0;
  int right() const { return x + w; }
  int bottom() const { return y + h; }
};

static void reveal(lv_obj_t *o, bool on) {
  if (!o) return;
  if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static std::string clock_text(float seconds) {
  if (!(seconds > 0)) return "0:00";
  const long total = static_cast<long>(seconds);
  const long h = total / 3600, m = (total / 60) % 60, s = total % 60;
  char out[16];
  if (h > 0) std::snprintf(out, sizeof(out), "%ld:%02ld:%02ld", h, m, s);
  else std::snprintf(out, sizeof(out), "%ld:%02ld", m, s);
  return out;
}

static const char *following_repeat(const std::string &mode) {
  if (mode == "off") return "all";
  if (mode == "all") return "one";
  return "off";
}

// ---------------------------------------------------------------------------------------------- the player's state

struct Player {
  std::string name, state, title, artist, album, source, repeat, picture;
  std::vector<std::string> favorites;
  float position = 0, duration = 0, volume = -1;
  uint32_t position_at = 0, features = 0;
  bool muted = false;
  int shuffle = -1;

  void read(JsonObjectConst d) {
    const char *n = d["name"] | "";
    if (n[0]) name = n;
    if (d["state"].isNull()) return;
    state = d["state"] | "";
    JsonObjectConst a = d["attributes"].as<JsonObjectConst>();
    title = a["media_title"] | "";
    artist = a["media_artist"] | "";
    album = a["media_album_name"] | "";
    source = a["source"] | "";
    repeat = a["repeat"] | "";
    picture = a["entity_picture"] | "";
    JsonArrayConst list = a["source_list"].as<JsonArrayConst>();
    if (!list.isNull()) {
      favorites.clear();
      for (JsonVariantConst v : list) {
        if (favorites.size() >= MAX_FAVORITES) break;
        const char *item = v | "";
        if (item[0]) favorites.emplace_back(item);
      }
    }
    position = a["media_position"] | 0.0f;
    duration = a["media_duration"] | 0.0f;
    position_at = a["media_position_updated_at"] | 0u;
    volume = a["volume_level"].isNull() ? -1.0f : (a["volume_level"] | 0.0f);
    muted = a["is_volume_muted"] | false;
    shuffle = a["shuffle"].isNull() ? -1 : ((a["shuffle"] | false) ? 1 : 0);
    features = a["supported_features"] | 0u;
  }

  bool running() const { return state == "playing" || state == "buffering"; }
  bool has_track() const { return !title.empty() || duration > 0; }
  bool has(uint32_t bits) const { return (features & bits) != 0; }
  bool may(uint32_t bits) const { return features == 0 || has(bits); }

  // What decides whether the cover has to be asked for again: the picture's own address changes with every new cover.
  std::string cover_key() const { return picture + "\x1f" + title + "\x1f" + artist + "\x1f" + source; }

  float now() const {
    if (!running() || duration <= 0 || position_at == 0) return position;
    const uint32_t t = tessera::epoch();
    if (t < position_at) return position;
    return std::min(position + static_cast<float>(t - position_at), duration);
  }
};

// What the tile and the card say instead of a title when there is nothing to show.
static std::string idle_note(const SonosMediaCard *owner, const std::string &entity, const Player &p) {
  if (entity.empty()) return owner->text("choose");
  if (p.state == "unavailable" || p.state == "unknown") return owner->text("unavailable");
  if (p.state == "off") return owner->text("off");
  if (!p.has_track()) return owner->text("nothing");
  return "";
}

static std::string byline(const Player &p, Font face) {
  std::string out = p.artist;
  if (!p.album.empty() && p.album != p.artist) {
    if (!out.empty()) out += ui::covers(" \xC2\xB7 ", face) ? " \xC2\xB7 " : ", ";
    out += p.album;
  }
  return out;
}

static std::string volume_text(const Player &p) {
  return p.volume >= 0 ? std::to_string(static_cast<int>(p.volume * 100.0f + 0.5f)) + "%" : "";
}

// The tile's second line: 0 automatic, 1 artist, 2 album, 3 volume. Automatic is "title · volume" on a name-and-status
// tile (a source stands in for a missing title) and "artist · album" next to a cover.
static std::string second_text(const Player &p, int mode, Font face, bool status_style) {
  switch (mode) {
    case 1: return p.artist;
    case 2: return p.album;
    case 3: return volume_text(p);
    default: break;
  }
  if (!status_style) return byline(p, face);
  const std::string head = !p.title.empty() ? p.title : p.source;
  const std::string vol = volume_text(p);
  if (head.empty()) return vol;
  if (vol.empty()) return head;
  return head + (ui::covers(" \xC2\xB7 ", face) ? " \xC2\xB7 " : ", ") + vol;
}

// What a key does. Play, shuffle, repeat, mute and the volume bar are wishes: Tessera shows them at once and the
// player's answer confirms them.
static void perform(const std::string &entity, const Player &p, Role role) {
  if (entity.empty()) return;
  switch (role) {
    case Role::PREVIOUS:
      tessera::action("media_player.media_previous_track", entity);
      break;
    case Role::NEXT:
      tessera::action("media_player.media_next_track", entity);
      break;
    case Role::PLAY:
      tessera::wish(entity, Wish::PLAYING, p.running() ? "0" : "1");
      break;
    case Role::SHUFFLE:
      tessera::wish(entity, Wish::SHUFFLE, p.shuffle == 1 ? "0" : "1");
      break;
    case Role::REPEAT:
      tessera::wish(entity, Wish::REPEAT, following_repeat(p.repeat));
      break;
    case Role::VOLUME_DOWN:
    case Role::VOLUME_UP:
      if (p.muted) tessera::wish(entity, Wish::MUTED, "0");
      else tessera::action(role == Role::VOLUME_UP ? "media_player.volume_up" : "media_player.volume_down", entity);
      break;
    default:
      break;
  }
}

// -------------------------------------------------------------------------------------------------- small widgets

// A key with an icon: round, or (square = true) a rounded rectangle. With `glass` it is a see-through haze of the ink
// instead of a coloured key. Build it first, then face(), move() and show().
struct Pad {
  Role role = Role::NONE;
  lv_obj_t *disc = nullptr, *mark = nullptr;
  int x = 0, y = 0, w = 0, h = 0;
  bool on = false, square = false, glass = false;

  void build(lv_obj_t *parent, bool square_shape = false) {
    square = square_shape;
    disc = ui::block(parent, theme::KEY);
    lv_obj_remove_flag(disc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(disc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(disc, 0, 0);
    mark = ui::label(disc, Font::ICON_SMALL, theme::INK);
    lv_obj_set_style_text_align(mark, LV_TEXT_ALIGN_CENTER, 0);
    show(false);
  }

  void show(bool v) {
    on = v;
    reveal(disc, v);
  }

  void face(uint32_t codepoint, theme::Role fill, theme::Role ink, bool bare = false) {
    ui::set_text(mark, ui::icon(codepoint));
    ui::set_color(mark, ink);
    if (bare) {
      ui::set_fill(disc, Tone::NORMAL, fill);
      lv_obj_set_style_bg_opa(disc, LV_OPA_TRANSP, 0);
    } else if (glass) {
      ui::set_fill(disc, Tone::NORMAL, theme::INK);
      lv_obj_set_style_bg_opa(disc, 40, 0);
    } else {
      ui::set_fill(disc, Tone::NORMAL, fill);
      lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    }
  }

  void move(int px, int py, int size) { move(px, py, size, size); }

  void move(int px, int py, int pw, int ph) {
    x = px;
    y = py;
    w = pw;
    h = ph;
    lv_obj_set_size(disc, w, h);
    lv_obj_set_pos(disc, x, y);
    lv_obj_set_style_radius(disc, square ? std::max(ui::px(6), std::min(w, h) / 4) : LV_RADIUS_CIRCLE, 0);
    const int ih = ui::line_height(Font::ICON_SMALL);
    lv_obj_set_width(mark, w);
    lv_obj_set_height(mark, ih);
    lv_obj_set_pos(mark, 0, (h - ih) / 2);
  }

  bool hit(const tessera::Point &p) const { return on && p.x >= x && p.x < x + w && p.y >= y && p.y < y + h; }
};

// A bar that fills from the left, with an optional round knob on the end of the fill.
struct Meter {
  lv_obj_t *rail = nullptr, *fill = nullptr, *knob = nullptr;
  theme::Role knob_role = theme::INK;
  int x = 0, y = 0, w = 0, h = 0, kd = 0;
  float shown = -1.0f;

  void build(lv_obj_t *parent, int knob_d = 0, theme::Role role = theme::INK) {
    rail = ui::block(parent, theme::TRACK);
    lv_obj_remove_flag(rail, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(rail, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(rail, 0, 0);
    fill = ui::block(rail, theme::ACCENT);
    lv_obj_remove_flag(fill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(fill, 0, 0);
    lv_obj_set_pos(fill, 0, 0);
    if (knob_d > 0) {
      kd = knob_d;
      knob_role = role;
      knob = ui::block(parent, role);
      lv_obj_remove_flag(knob, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_remove_flag(knob, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_set_style_pad_all(knob, 0, 0);
      lv_obj_set_style_radius(knob, LV_RADIUS_CIRCLE, 0);
      lv_obj_set_size(knob, kd, kd);
    }
    show(false);
  }

  void show(bool v, bool with_knob = true) {
    reveal(rail, v);
    reveal(knob, v && with_knob);
  }

  void place(const Box &b) {
    x = b.x;
    y = b.y;
    w = std::max(1, b.w);
    h = std::max(1, b.h);
    lv_obj_set_size(rail, w, h);
    lv_obj_set_pos(rail, x, y);
    lv_obj_set_style_radius(rail, h / 2, 0);
    lv_obj_set_style_radius(fill, h / 2, 0);
    shown = -1.0f;
    set(0.0f);
  }

  void set(float fraction) {
    const float f = std::max(0.0f, std::min(1.0f, fraction));
    if (f == shown) return;
    shown = f;
    const int fw = std::max(0, std::min(w, static_cast<int>(w * f + 0.5f)));
    lv_obj_set_size(fill, fw, h);
    if (knob) lv_obj_set_pos(knob, x + fw - kd / 2, y + h / 2 - kd / 2);
  }

  void tone(Tone t) { ui::set_fill(fill, t, theme::ACCENT); }

  void restyle() {
    ui::set_fill(rail, Tone::NORMAL, theme::TRACK);
    ui::set_fill(fill, Tone::NORMAL, theme::ACCENT);
    if (knob) ui::set_fill(knob, Tone::NORMAL, knob_role);
  }
};

// The cover's place: a blue cell with a blue speaker icon, and over it the picture once there is one.
struct Art {
  lv_obj_t *block = nullptr, *mark = nullptr, *picture = nullptr;
  std::string last_key;
  bool seen = false, pending = false;
  uint32_t due = 0;

  void build(lv_obj_t *parent, const std::string &entity) {
    block = ui::block(parent, theme::TRACK);
    lv_obj_remove_flag(block, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(block, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(block, 0, 0);
    mark = ui::label(block, Font::ICON, theme::INK);
    ui::set_text(mark, ui::icon(glyph::SPEAKER));
    lv_obj_set_style_text_align(mark, LV_TEXT_ALIGN_CENTER, 0);
    tint();
    if (ui::pictures()) {
      picture = ui::picture(parent, tessera::Placeholder::NONE);
      if (!entity.empty()) ui::set_picture(picture, "cover:" + entity, tessera::Fit::COVER);
    }
  }

  // The cell is the blue at 40 %, the icon the same blue without any transparency.
  void tint() {
    const lv_color_t blue = ui::card_color(CELL_BLUE);
    lv_obj_set_style_bg_color(block, blue, 0);
    lv_obj_set_style_bg_opa(block, LV_OPA_40, 0);
    lv_obj_set_style_text_color(mark, blue, 0);
  }

  // A new cover (a new station, track or picture): the same address is not asked for again by itself, so the place is
  // emptied now and the address is set again a moment later, once Home Assistant has the new picture.
  void follow(const std::string &entity, const std::string &key) {
    if (!picture || entity.empty() || key == last_key) return;
    const bool first = !seen;
    seen = true;
    last_key = key;
    if (first) return;
    ui::set_picture(picture, "");
    pending = true;
    due = esphome::millis() + COVER_RETRY_MS;
  }

  void tick(const std::string &entity) {
    if (!pending || !picture || static_cast<int32_t>(esphome::millis() - due) < 0) return;
    pending = false;
    ui::set_picture(picture, "cover:" + entity, tessera::Fit::COVER);
  }

  void place(const Box &b) {
    lv_obj_set_size(block, b.w, b.h);
    lv_obj_set_pos(block, b.x, b.y);
    const int ih = ui::line_height(Font::ICON);
    lv_obj_set_size(mark, b.w, ih);
    lv_obj_set_pos(mark, 0, (b.h - ih) / 2);
    if (picture) {
      lv_obj_set_size(picture, b.w, b.h);
      lv_obj_set_pos(picture, b.x, b.y);
    }
  }

  void hide() {
    reveal(block, false);
    reveal(picture, false);
  }

  void restyle() { tint(); }
};

// ----------------------------------------------------------------------------------- the colour of the card's ground

// The main colour of the picture a place shows, muted and darkened like Tessera's own media card: read from the picture
// the screen holds, best effort. False when the picture cannot be read (another widget, another pixel format): the card
// then keeps its own ground.
static bool cover_ground(lv_obj_t *place, lv_color_t &out) {
#if LV_USE_IMAGE
  if (!place) return false;
  const lv_image_dsc_t *dsc = nullptr;
  auto probe = [&](lv_obj_t *o) {
    if (dsc || !o || !lv_obj_has_class(o, &lv_image_class)) return;
    const void *src = lv_image_get_src(o);
    if (src && lv_image_src_get_type(src) == LV_IMAGE_SRC_VARIABLE) dsc = static_cast<const lv_image_dsc_t *>(src);
  };
  probe(place);
  for (uint32_t i = 0; !dsc && i < lv_obj_get_child_count(place); ++i) probe(lv_obj_get_child(place, i));
  if (!dsc || !dsc->data) return false;

  const int w = dsc->header.w, h = dsc->header.h;
  if (w < 4 || h < 4) return false;
  const uint8_t *data = dsc->data;
  const lv_color_format_t cf = static_cast<lv_color_format_t>(dsc->header.cf);
  int bytes = 0;
  switch (cf) {
    case LV_COLOR_FORMAT_RGB565: bytes = 2; break;
    case LV_COLOR_FORMAT_RGB888: bytes = 3; break;
    case LV_COLOR_FORMAT_XRGB8888:
    case LV_COLOR_FORMAT_ARGB8888: bytes = 4; break;
    case LV_COLOR_FORMAT_I8: bytes = 1; break;
    default: return false;
  }
  const int stride = dsc->header.stride ? static_cast<int>(dsc->header.stride) : w * bytes;

  auto pixel = [&](int px, int py, int &r, int &g, int &b) -> bool {
    const uint8_t *row = data + (cf == LV_COLOR_FORMAT_I8 ? 1024 : 0) + py * stride;
    switch (cf) {
      case LV_COLOR_FORMAT_RGB565: {
        uint16_t v;
        std::memcpy(&v, row + px * 2, 2);
        r = ((v >> 11) & 31) * 255 / 31;
        g = ((v >> 5) & 63) * 255 / 63;
        b = (v & 31) * 255 / 31;
        return true;
      }
      case LV_COLOR_FORMAT_RGB888: {
        const uint8_t *p = row + px * 3;
        b = p[0];
        g = p[1];
        r = p[2];
        return true;
      }
      case LV_COLOR_FORMAT_XRGB8888:
      case LV_COLOR_FORMAT_ARGB8888: {
        const uint8_t *p = row + px * 4;
        b = p[0];
        g = p[1];
        r = p[2];
        return cf == LV_COLOR_FORMAT_XRGB8888 || p[3] >= 128;
      }
      default: {
        const uint8_t *e = data + row[px] * 4;
        b = e[0];
        g = e[1];
        r = e[2];
        return true;
      }
    }
  };

  uint32_t count[64] = {}, sr[64] = {}, sg[64] = {}, sb[64] = {};
  const int step_x = std::max(1, w / 20), step_y = std::max(1, h / 20);
  for (int py = 0; py < h; py += step_y) {
    for (int px = 0; px < w; px += step_x) {
      int r, g, b;
      if (!pixel(px, py, r, g, b)) continue;
      const int hi = std::max(r, std::max(g, b)), lo = std::min(r, std::min(g, b));
      if (hi < 40 || lo > 215) continue;  // nearly black or nearly white says nothing of the cover's colour
      const int bin = (r >> 6) * 16 + (g >> 6) * 4 + (b >> 6);
      ++count[bin];
      sr[bin] += r;
      sg[bin] += g;
      sb[bin] += b;
    }
  }
  int best = -1;
  for (int i = 0; i < 64; ++i)
    if (count[i] >= 8 && (best < 0 || count[i] > count[best])) best = i;
  if (best < 0) return false;
  int r = static_cast<int>(sr[best] / count[best]);
  int g = static_cast<int>(sg[best] / count[best]);
  int b = static_cast<int>(sb[best] / count[best]);
  // Muted and darker: pull the colour towards its grey, then take 70 % of it.
  const int lum = (r * 3 + g * 6 + b) / 10;
  r = (r * 60 + lum * 40) / 100 * 70 / 100;
  g = (g * 60 + lum * 40) / 100 * 70 / 100;
  b = (b * 60 + lum * 40) / 100 * 70 / 100;
  out = lv_color_make(r, g, b);
  return true;
#else
  (void) place;
  (void) out;
  return false;
#endif
}

// A block behind everything in the card's room that takes the cover's colour; a little see-through. Dark look only.
struct Ground {
  lv_obj_t *block = nullptr;

  void build(lv_obj_t *parent, int w, int h) {
    block = ui::block(parent, theme::TRACK);
    lv_obj_remove_flag(block, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(block, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(block, 0, 0);
    lv_obj_set_style_radius(block, 0, 0);
    lv_obj_set_size(block, w, h);
    lv_obj_set_pos(block, 0, 0);
    clear();
  }

  void set(lv_color_t c) {
    if (lv_color_brightness(ui::color(theme::PAGE)) > 140) return clear();
    lv_obj_set_style_bg_color(block, c, 0);
    lv_obj_set_style_bg_opa(block, LV_OPA_80, 0);
  }

  void clear() { lv_obj_set_style_bg_opa(block, LV_OPA_TRANSP, 0); }
};

// ------------------------------------------------------------------------------------------------------- the tile

class SonosTile : public tessera::Tile {
 public:
  explicit SonosTile(SonosMediaCard *owner) : owner_(owner) {}

  void create(const tessera::TileContext &c) override {
    w_ = c.width;
    h_ = c.height;
    slot_ = c.tile;
    entity_ = c.entity ? c.entity : "";
    custom_name_ = c.name ? c.name : "";
    const std::string display = c.options["display"] | "name_status";
    display_ = display == "cover" ? Display::COVER : Display::STATUS;
    const std::string controls = c.options["controls"] | "playback";
    controls_ = controls == "volume" ? Controls::VOLUME : controls == "none" ? Controls::NONE : Controls::PLAYBACK;
    const std::string second = c.options["second_line"] | "auto";
    second_ = second == "artist" ? 1 : second == "album" ? 2 : second == "volume" ? 3 : 0;
    roll_title_ = c.options["roll_title"] | true;
    roll_second_ = c.options["roll_second"] | true;

    cover_only_ = c.columns == 1 && c.rows == 1;
    wide_ = !cover_only_ && w_ >= h_ * 5 / 4;
    pad_ = ui::px(8);
    gap_ = ui::px(6);
    if (display_ == Display::STATUS) {
      title_face_ = cover_only_ ? Font::BODY_LARGE : Font::TITLE;
      artist_face_ = Font::BODY;
    } else {
      title_face_ = cover_only_ ? Font::BODY_LARGE : (wide_ && w_ > ui::mm(70)) ? Font::HEADLINE : Font::TITLE;
      artist_face_ = (wide_ && w_ > ui::mm(70)) ? Font::BODY_LARGE : Font::BODY;
    }

    art_.build(c.parent, entity_);
    title_ = ui::label(c.parent, title_face_, theme::INK);
    artist_ = ui::label(c.parent, artist_face_, theme::INK_SOFT);
    note_ = ui::text(c.parent, Font::BODY, theme::MUTED);
    lv_obj_set_style_text_align(note_, LV_TEXT_ALIGN_CENTER, 0);
    meter_.build(c.parent);
    const bool vol = controls_ == Controls::VOLUME;
    const Role roles[3] = {vol ? Role::VOLUME_DOWN : Role::PREVIOUS, Role::PLAY,
                           vol ? Role::VOLUME_UP : Role::NEXT};
    for (int i = 0; i < 3; ++i) {
      pads_[i].role = roles[i];
      pads_[i].build(c.parent, true);
    }
    arrange();
    ui::marquee(title_, roll_title_);
    ui::marquee(artist_, roll_second_);
    refresh();
  }

  void on_state(JsonObjectConst data) override {
    player_.read(data);
    art_.follow(entity_, player_.cover_key());
    refresh();
  }

  void on_tick(uint32_t) override {
    art_.tick(entity_);
    if (bar_shown_ && player_.duration > 0) meter_.set(player_.now() / player_.duration);
  }

  void on_theme() override {
    art_.restyle();
    ui::set_color(title_, theme::INK);
    ui::set_color(artist_, theme::INK_SOFT);
    ui::set_color(note_, theme::MUTED);
    meter_.restyle();
    refresh();
  }

  void on_picture(lv_obj_t *place, tessera::PictureState state) override {
    if (place != art_.picture) return;
    cover_shown_ = state == tessera::PictureState::SHOWN;
    refresh();
  }

  void on_tap() override {
    const tessera::Point p = tessera::tap_point();
    for (auto &pad : pads_)
      if (pad.hit(p)) return perform(entity_, player_, pad.role);
    if (!entity_.empty()) tessera::open_card(owner_->plugin_id(), "player", entity_, slot_);
  }

 private:
  std::string display_name() const { return !custom_name_.empty() ? custom_name_ : player_.name; }

  void arrange() {
    const int lt = ui::line_height(title_face_), la = ui::line_height(artist_face_);
    const int block_h = lt + ui::px(2) + la;
    const int body_h = ui::line_height(Font::BODY);
    const bool want_keys = controls_ != Controls::NONE;
    const int bar_h = ui::px(4);
    keys_on_ = bar_on_ = false;
    keys_n_ = 3;

    if (cover_only_) {
      art_box_ = {0, 0, w_, h_};
      title_box_ = {pad_, h_ - pad_ - lt, w_ - 2 * pad_, lt};
      artist_box_ = {};
      note_box_ = {pad_, (h_ - 2 * body_h) / 2, w_ - 2 * pad_, 2 * body_h};
      lv_obj_set_style_text_align(title_, LV_TEXT_ALIGN_CENTER, 0);
    } else if (wide_) {
      // The cover at the left, the words in the middle of the tile, the keys at the right. The keys keep their size.
      const int d = std::max(ui::mm(8), std::min(h_ - 2 * pad_, w_ * 40 / 100));
      art_box_ = {pad_, (h_ - d) / 2, d, d};
      const int tx = art_box_.right() + 2 * gap_;
      const int tw = std::max(1, w_ - tx - pad_);
      lv_obj_set_style_text_align(title_, LV_TEXT_ALIGN_LEFT, 0);
      note_box_ = {tx, (h_ - 2 * body_h) / 2, tw, 2 * body_h};
      key_h_ = std::max(ui::mm(5), std::min(ui::mm(9), (h_ - 2 * pad_) * 60 / 100));
      key_w_ = key_h_ * 7 / 5;
      const int keys_w = 3 * key_w_ + 2 * gap_;
      const bool below = want_keys && keys_w <= tw && h_ - 2 * pad_ >= block_h + 2 * gap_ + key_h_ + bar_h;
      const int top = (h_ - block_h) / 2;
      if (below) {
        // A tall tile: the keys under the words, with the bar between.
        title_box_ = {tx, pad_, tw, lt};
        artist_box_ = {tx, pad_ + lt + ui::px(2), tw, la};
        keys_x_ = tx + (tw - keys_w) / 2;
        keys_y_ = h_ - pad_ - key_h_;
        bar_box_ = {tx, keys_y_ - gap_ - bar_h, tw, bar_h};
        keys_on_ = bar_on_ = true;
      } else if (want_keys) {
        // A low tile: the keys stand beside the words and never shrink; the words give way.
        keys_n_ = keys_w <= tw ? 3 : (key_w_ <= tw ? 1 : 0);
        if (keys_n_ > 0) {
          const int rw = keys_n_ * key_w_ + (keys_n_ - 1) * gap_;
          const int text_w = std::max(1, tw - rw - gap_);
          title_box_ = {tx, top, text_w, lt};
          artist_box_ = {tx, top + lt + ui::px(2), text_w, la};
          keys_x_ = w_ - pad_ - rw;
          keys_y_ = (h_ - key_h_) / 2;
          keys_on_ = true;
        } else {
          title_box_ = {tx, top, tw, lt};
          artist_box_ = {tx, top + lt + ui::px(2), tw, la};
        }
      } else {
        title_box_ = {tx, top, tw, lt};
        artist_box_ = {tx, top + lt + ui::px(2), tw, la};
      }
    } else {
      // A narrow tile: the cover on top, the words under it, keys at the foot when there is room.
      const int d = std::max(ui::mm(8), std::min(w_ - 2 * pad_, h_ * 45 / 100));
      art_box_ = {(w_ - d) / 2, pad_, d, d};
      const int tx = pad_, tw = w_ - 2 * pad_;
      const int top = art_box_.bottom() + gap_;
      title_box_ = {tx, top, tw, lt};
      artist_box_ = {tx, top + lt + ui::px(2), tw, la};
      note_box_ = {tx, top, tw, 2 * body_h};
      lv_obj_set_style_text_align(title_, LV_TEXT_ALIGN_LEFT, 0);
      key_w_ = (tw - 2 * gap_) / 3;
      key_h_ = std::min(ui::mm(9), key_w_ * 5 / 7);
      const int below = artist_box_.bottom() + gap_, bottom = h_ - pad_;
      if (want_keys && key_h_ >= ui::mm(5) && bottom - below >= key_h_ + gap_ + bar_h) {
        keys_x_ = tx;
        keys_y_ = bottom - key_h_;
        bar_box_ = {tx, keys_y_ - gap_ - bar_h, tw, bar_h};
        keys_on_ = bar_on_ = true;
      } else if (bottom - below >= bar_h + gap_) {
        bar_box_ = {tx, bottom - bar_h, tw, bar_h};
        bar_on_ = true;
      }
    }

    art_.place(art_box_);
    lv_obj_set_width(title_, std::max(1, title_box_.w));
    lv_obj_set_pos(title_, title_box_.x, title_box_.y);
    lv_obj_set_width(artist_, std::max(1, artist_box_.w));
    lv_obj_set_pos(artist_, artist_box_.x, artist_box_.y);
    lv_obj_set_size(note_, std::max(1, note_box_.w), std::max(1, note_box_.h));
    lv_obj_set_pos(note_, note_box_.x, note_box_.y);
    if (bar_on_) meter_.place(bar_box_);
    if (keys_on_) {
      int slot = 0;
      for (int i = 0; i < 3; ++i) {
        if (!uses(i)) continue;
        pads_[i].move(keys_x_ + slot * (key_w_ + gap_), keys_y_, key_w_, key_h_);
        ++slot;
      }
    }
  }

  // With room for one key only, that is the play key.
  bool uses(int i) const { return keys_n_ == 3 || i == 1; }

  void refresh() {
    const std::string note = idle_note(owner_, entity_, player_);
    const bool live = note.empty();
    const bool usable = !entity_.empty() && player_.state != "unavailable" && player_.state != "unknown";
    const bool status = display_ == Display::STATUS;

    std::string first, second;
    bool note_on = false;
    if (cover_only_) {
      first = status ? display_name() : (live ? player_.title : "");
      if (first.empty() && live) first = player_.title;
      note_on = !live;
    } else if (status) {
      // The speaker's name, and under it what it does.
      first = display_name();
      second = live ? second_text(player_, second_, artist_face_, true) : note;
      if (first.empty()) {
        first = second;
        second.clear();
      }
    } else {
      first = live ? player_.title : "";
      second = live ? second_text(player_, second_, artist_face_, false) : "";
      note_on = !live;
    }
    ui::set_text(note_, note_on ? note : "");
    reveal(note_, note_on);
    ui::set_text(title_, first);
    ui::set_text(artist_, second);
    reveal(title_, !first.empty() && !(cover_only_ && cover_shown_));
    reveal(artist_, !second.empty() && !cover_only_);

    bar_shown_ = live && bar_on_ && player_.duration > 0;
    meter_.show(bar_shown_);
    if (bar_shown_) meter_.set(player_.now() / player_.duration);

    const bool keys = keys_on_ && usable;
    const bool vol = player_.has(feature::VOLUME_STEP | feature::VOLUME_SET);
    for (int i = 0; i < 3; ++i) {
      Pad &pad = pads_[i];
      const bool use = keys && uses(i);
      switch (pad.role) {
        case Role::PREVIOUS:
          pad.face(glyph::PREVIOUS, theme::KEY, theme::INK);
          pad.show(use && player_.may(feature::PREVIOUS));
          break;
        case Role::NEXT:
          pad.face(glyph::NEXT, theme::KEY, theme::INK);
          pad.show(use && player_.may(feature::NEXT));
          break;
        case Role::VOLUME_DOWN:
          pad.face(player_.muted ? glyph::VOLUME_MUTED : glyph::VOLUME_DOWN, theme::KEY, theme::INK);
          pad.show(use && vol);
          break;
        case Role::VOLUME_UP:
          pad.face(glyph::VOLUME_UP, theme::KEY, theme::INK);
          pad.show(use && vol);
          break;
        default:
          pad.face(player_.running() ? glyph::PAUSE : glyph::PLAY, theme::KEY, theme::INK);
          pad.show(use && player_.may(feature::PAUSE | feature::PLAY));
          break;
      }
    }
  }

  SonosMediaCard *owner_;
  Player player_;
  Art art_;
  Meter meter_;
  Pad pads_[3];
  std::string entity_, custom_name_;
  Box art_box_, title_box_, artist_box_, note_box_, bar_box_;
  int w_ = 0, h_ = 0, slot_ = -1, pad_ = 0, gap_ = 0, key_w_ = 0, key_h_ = 0, keys_x_ = 0, keys_y_ = 0, second_ = 0;
  int keys_n_ = 3;
  Controls controls_ = Controls::PLAYBACK;
  Display display_ = Display::STATUS;
  Font title_face_ = Font::TITLE, artist_face_ = Font::BODY;
  bool cover_only_ = false, wide_ = false, keys_on_ = false, bar_on_ = false, bar_shown_ = false;
  bool cover_shown_ = false, roll_title_ = true, roll_second_ = true;
  lv_obj_t *title_ = nullptr, *artist_ = nullptr, *note_ = nullptr;
};

// ------------------------------------------------------------------------------------------- the favourites list

// A popup over the card: the player's favourites, one row each; a tap plays that favourite.
class FavoritesList : public tessera::Popup {
 public:
  FavoritesList(SonosMediaCard *owner, std::string entity, std::vector<std::string> names, std::string active)
      : owner_(owner), entity_(std::move(entity)), names_(std::move(names)), active_(std::move(active)) {}

  void open(const tessera::PopupContext &c) override {
    w_ = c.width;
    head_ = c.key;
    gap_ = ui::px(6);
    inset_ = ui::px(10);

    const char *words = owner_->text("favorites");
    heading_ = ui::label(c.parent, Font::TITLE, theme::INK);
    ui::set_text(heading_, words[0] ? words : "Favorites");
    lv_obj_set_width(heading_, std::max(1, c.width - c.corner));
    lv_obj_set_pos(heading_, 0, (head_ - ui::line_height(Font::TITLE)) / 2);

    row_h_ = std::max(ui::mm(9), ui::line_height(Font::BODY_LARGE) + 2 * gap_);
    first_y_ = head_ + gap_;
    const int n = static_cast<int>(names_.size());
    int room = c.height - first_y_;
    const bool all_fit = n * row_h_ <= room;
    if (!all_fit) room -= head_ + gap_;
    per_page_ = std::max(1, std::min(n, room / row_h_));
    pages_ = std::max(1, (n + per_page_ - 1) / per_page_);
    paged_ = !all_fit;
    nav_y_ = first_y_ + per_page_ * row_h_ + gap_;
    for (int i = 0; i < n; ++i)
      if (names_[i] == active_) page_ = i / per_page_;

    for (int i = 0; i < per_page_; ++i) {
      Row r;
      const int y = first_y_ + i * row_h_;
      r.text = ui::label(c.parent, Font::BODY_LARGE, theme::INK);
      lv_obj_set_width(r.text, std::max(1, w_ - 2 * inset_));
      lv_obj_set_pos(r.text, inset_, y + (row_h_ - ui::line_height(Font::BODY_LARGE)) / 2);
      r.line = ui::block(c.parent, theme::TRACK);
      lv_obj_remove_flag(r.line, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_remove_flag(r.line, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_set_style_pad_all(r.line, 0, 0);
      lv_obj_set_size(r.line, w_, ui::px(1));
      lv_obj_set_pos(r.line, 0, y + row_h_ - ui::px(1));
      rows_.push_back(r);
    }
    if (paged_) {
      back_.role = Role::PREVIOUS;
      forward_.role = Role::NEXT;
      back_.build(c.parent);
      forward_.build(c.parent);
      counter_ = ui::label(c.parent, Font::BODY, theme::MUTED);
      lv_obj_set_style_text_align(counter_, LV_TEXT_ALIGN_CENTER, 0);
      lv_obj_set_width(counter_, std::max(1, w_ - 2 * head_));
      lv_obj_set_pos(counter_, head_, nav_y_ + (head_ - ui::line_height(Font::BODY)) / 2);
    }
    paint();
  }

  void on_theme() override {
    ui::set_color(heading_, theme::INK);
    if (counter_) ui::set_color(counter_, theme::MUTED);
    for (auto &r : rows_) ui::set_fill(r.line, Tone::NORMAL, theme::TRACK);
    paint();
  }

  void on_tap() override {
    const tessera::Point p = tessera::tap_point();
    if (paged_) {
      if (back_.hit(p)) {
        page_ = (page_ + pages_ - 1) % pages_;
        return paint();
      }
      if (forward_.hit(p)) {
        page_ = (page_ + 1) % pages_;
        return paint();
      }
    }
    for (int i = 0; i < per_page_; ++i) {
      const int y = first_y_ + i * row_h_;
      const int index = page_ * per_page_ + i;
      if (index < static_cast<int>(names_.size()) && p.x >= 0 && p.x < w_ && p.y >= y && p.y < y + row_h_)
        return choose(index);
    }
  }

 private:
  struct Row {
    lv_obj_t *text = nullptr, *line = nullptr;
  };

  void paint() {
    const int n = static_cast<int>(names_.size());
    for (int i = 0; i < per_page_; ++i) {
      const int index = page_ * per_page_ + i;
      const bool used = index < n;
      reveal(rows_[i].text, used);
      reveal(rows_[i].line, used);
      if (!used) continue;
      ui::set_text(rows_[i].text, names_[index]);
      ui::set_color(rows_[i].text, names_[index] == active_ ? theme::ACCENT : theme::INK);
    }
    if (paged_) {
      back_.face(glyph::PREVIOUS, theme::KEY, theme::INK);
      back_.move(0, nav_y_, head_);
      back_.show(true);
      forward_.face(glyph::NEXT, theme::KEY, theme::INK);
      forward_.move(w_ - head_, nav_y_, head_);
      forward_.show(true);
      char text[16];
      std::snprintf(text, sizeof(text), "%d/%d", page_ + 1, pages_);
      ui::set_text(counter_, text);
    }
  }

  void choose(int index) {
    JsonDocument d;
    d["source"] = names_[index];
    tessera::action("media_player.select_source", entity_, d);
    tessera::close_popup(owner_);
  }

  SonosMediaCard *owner_;
  std::string entity_;
  std::vector<std::string> names_;
  std::string active_;
  std::vector<Row> rows_;
  Pad back_, forward_;
  lv_obj_t *heading_ = nullptr, *counter_ = nullptr;
  int w_ = 0, head_ = 0, gap_ = 0, inset_ = 0, row_h_ = 0, first_y_ = 0, nav_y_ = 0;
  int per_page_ = 1, pages_ = 1, page_ = 0;
  bool paged_ = false;
};

// ------------------------------------------------------------------------------------------------------- the card
//
// Laid out with the same measures as Tessera's own media card: a cover of at most about 200 px, the title and artist,
// the seek bar with its times, the keys with shuffle and repeat at the ends, and a volume row with the favourites key
// at its right end. A card lying down puts the cover at the left; a card standing up stacks everything.

class SonosCard : public tessera::Card {
 public:
  explicit SonosCard(SonosMediaCard *owner) : owner_(owner) {}

  void open(const tessera::CardContext &c) override {
    w_ = c.width;
    h_ = c.height;
    entity_ = c.entity ? c.entity : "";
    pictures_ = ui::pictures();

    const bool large = ui::large();
    key_h_ = ui::px(large ? 52 : 34);
    play_h_ = ui::px(large ? 64 : 40);
    side_h_ = ui::px(large ? 32 : 22);
    key_gap_ = ui::px(large ? 28 : 14);
    min_gap_ = ui::px(large ? 12 : 8);
    gap_ = ui::px(large ? 12 : 6);
    margin_ = ui::px(large ? 24 : 10);
    max_art_ = ui::px(large ? 200 : 120);
    bar_h_ = ui::px(large ? 6 : 4);
    slider_h_ = ui::px(large ? 20 : 12);
    knob_h_ = slider_h_ + 2 * ui::px(large ? 4 : 3);
    seek_knob_ = bar_h_ + ui::px(large ? 14 : 10);
    title_h_ = ui::line_height(Font::HEADLINE);
    artist_h_ = ui::line_height(Font::BODY_LARGE);
    small_h_ = ui::line_height(Font::BODY);
    time_w_ = std::max(ui::px(large ? 48 : 34), ui::text_width("00:00", Font::BODY) + ui::px(2));
    reach_ = ::ui::control_max_width();
    area_h_ = h_ - ui::px(large ? 12 : 6);

    // Everything is made first, the ground at the very back; the plan below only places it.
    ground_.build(c.parent, w_, h_);
    for (int i = 0; i < 8; ++i) {
      pads_[i].role = static_cast<Role>(i);
      pads_[i].build(c.parent);
    }
    // All keys but play and the bare shuffle and repeat are a see-through haze.
    for (Role r : {Role::PREVIOUS, Role::NEXT, Role::VOLUME_DOWN, Role::VOLUME_UP, Role::FAVORITES})
      pads_[static_cast<int>(r)].glass = true;
    dot_ = ui::block(c.parent, theme::ACCENT);
    lv_obj_remove_flag(dot_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(dot_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(dot_, 0, 0);
    lv_obj_set_style_radius(dot_, LV_RADIUS_CIRCLE, 0);
    reveal(dot_, false);
    progress_.build(c.parent, seek_knob_, theme::INK);
    volume_.build(c.parent, knob_h_, theme::SLIDER_KNOB);
    art_.build(c.parent, entity_);

    if (!plan(key_h_) && (wide_ || !pictures_)) plan(side_h_);

    if (art_r_.w > 0) art_.place(art_r_);
    else art_.hide();
    progress_.place(bar_r_);
    volume_.place(vbar_r_);
    auto put = [&](Role role, const Box &b) { pads_[static_cast<int>(role)].move(b.x, b.y, b.w); };
    put(Role::PREVIOUS, prev_r_);
    put(Role::PLAY, play_r_);
    put(Role::NEXT, next_r_);
    put(Role::SHUFFLE, shuffle_r_);
    put(Role::REPEAT, repeat_r_);
    put(Role::VOLUME_DOWN, minus_r_);
    put(Role::VOLUME_UP, plus_r_);
    put(Role::FAVORITES, fav_r_);
    const int dd = ui::px(large ? 5 : 4);
    lv_obj_set_size(dot_, dd, dd);
    lv_obj_set_pos(dot_, shuffle_r_.x + shuffle_r_.w / 2 - dd / 2, shuffle_r_.bottom() + ui::px(2));

    const lv_text_align_t align = wide_ ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER;
    title_ = ui::label(c.parent, Font::HEADLINE, theme::INK);
    lv_obj_set_width(title_, std::max(1, title_r_.w));
    lv_obj_set_pos(title_, title_r_.x, title_r_.y);
    lv_obj_set_style_text_align(title_, align, 0);
    ui::marquee(title_);
    artist_ = ui::label(c.parent, Font::BODY_LARGE, theme::INK_SOFT);
    lv_obj_set_width(artist_, std::max(1, artist_r_.w));
    lv_obj_set_pos(artist_, artist_r_.x, artist_r_.y);
    lv_obj_set_style_text_align(artist_, align, 0);
    ui::marquee(artist_);
    note_ = ui::text(c.parent, Font::BODY, theme::MUTED);
    lv_obj_set_size(note_, std::max(1, title_r_.w), 2 * small_h_);
    lv_obj_set_pos(note_, title_r_.x, title_r_.y);
    lv_obj_set_style_text_align(note_, LV_TEXT_ALIGN_CENTER, 0);

    elapsed_ = ui::label(c.parent, Font::BODY, theme::MUTED);
    lv_obj_set_width(elapsed_, std::max(1, elapsed_r_.w));
    lv_obj_set_pos(elapsed_, elapsed_r_.x, elapsed_r_.y);
    total_ = ui::label(c.parent, Font::BODY, theme::MUTED);
    lv_obj_set_width(total_, std::max(1, total_r_.w));
    lv_obj_set_pos(total_, total_r_.x, total_r_.y);
    lv_obj_set_style_text_align(total_, LV_TEXT_ALIGN_RIGHT, 0);
    reveal(elapsed_, false);
    reveal(total_, false);

    refresh();
  }

  void on_state(JsonObjectConst data) override {
    const std::string before = player_.title;
    player_.read(data);
    art_.follow(entity_, player_.cover_key());
    if (seeking_ && (player_.title != before || std::fabs(player_.position - seek_to_) <= 3.0f)) seeking_ = false;
    refresh();
  }

  void on_tick(uint32_t) override {
    art_.tick(entity_);
    if (seeking_ && esphome::millis() >= seek_until_) seeking_ = false;
    paint_progress();
  }

  void on_theme() override {
    art_.restyle();
    ui::set_color(title_, theme::INK);
    ui::set_color(artist_, theme::INK_SOFT);
    ui::set_color(note_, theme::MUTED);
    ui::set_color(elapsed_, theme::MUTED);
    ui::set_color(total_, theme::MUTED);
    ui::set_fill(dot_, Tone::NORMAL, theme::ACCENT);
    progress_.restyle();
    volume_.restyle();
    refresh();
  }

  // The cover is on its place: the ground takes its main colour, or keeps its own when that cannot be read.
  void on_picture(lv_obj_t *place, tessera::PictureState state) override {
    if (place != art_.picture) return;
    lv_color_t colour;
    if (state == tessera::PictureState::SHOWN && cover_ground(place, colour)) ground_.set(colour);
    else ground_.clear();
  }

  void on_tap() override {
    const tessera::Point p = tessera::tap_point();
    for (auto &pad : pads_) {
      if (!pad.hit(p)) continue;
      if (pad.role == Role::FAVORITES) return open_favorites();
      return perform(entity_, player_, pad.role);
    }
    const int slop = ui::mm(4);
    if (progress_shown_ && !stream_ && p.x >= bar_r_.x && p.x <= bar_r_.right() && p.y >= bar_r_.y - slop &&
        p.y <= bar_r_.bottom() + slop)
      return seek((p.x - bar_r_.x) / static_cast<float>(std::max(1, bar_r_.w)));
    if (volume_shown_ && p.x >= vbar_r_.x && p.x <= vbar_r_.right() && p.y >= vol_row_y_ - slop &&
        p.y <= vol_row_y_ + vkey_ + slop)
      return set_volume((p.x - vbar_r_.x) / static_cast<float>(std::max(1, vbar_r_.w)));
  }

 private:
  // The bar's row: elapsed time, bar, total time on one small line.
  int bar_row(int x, int w, int y, bool with_times) {
    const int tw = with_times && w >= 4 * time_w_ ? time_w_ : 0;
    times_on_ = tw > 0;
    const int row_h = times_on_ ? small_h_ : bar_h_;
    elapsed_r_ = {x, y, tw, small_h_};
    total_r_ = {x + w - tw, y, tw, small_h_};
    const int side = tw ? tw + gap_ / 2 + seek_knob_ / 2 : 0;
    bar_r_ = {x + side, y + (row_h - bar_h_) / 2, std::max(1, w - 2 * side), bar_h_};
    return row_h;
  }

  // The keys: previous, play, next, with shuffle and repeat at the ends where the row has room for them.
  void key_row(int x, int w, int y) {
    const int with_sides = 2 * key_h_ + play_h_ + 2 * key_gap_ + 2 * (side_h_ + key_gap_);
    sides_ = w >= with_sides;
    const int inner = sides_ ? w - 2 * (side_h_ + key_gap_) : w;
    const int gap = std::max(min_gap_, std::min(key_gap_, (inner - 2 * key_h_ - play_h_) / 2));
    const int rw = 2 * key_h_ + play_h_ + 2 * gap, rx = x + (w - rw) / 2;
    prev_r_ = {rx, y + (play_h_ - key_h_) / 2, key_h_, key_h_};
    play_r_ = {rx + key_h_ + gap, y, play_h_, play_h_};
    next_r_ = {play_r_.right() + gap, prev_r_.y, key_h_, key_h_};
    shuffle_r_ = {prev_r_.x - key_gap_ - side_h_, play_r_.y + play_h_ / 2 - side_h_ / 2, side_h_, side_h_};
    repeat_r_ = {next_r_.right() + key_gap_, shuffle_r_.y, side_h_, side_h_};
  }

  // Works out where everything goes for a volume row `vh` tall; says whether the artist line fits.
  bool plan(int vh) {
    const int g = gap_;
    const int row_w = std::min(w_ - 2 * margin_, reach_), row_x = (w_ - row_w) / 2, row_y = area_h_ - vh;
    vol_row_y_ = row_y;
    vkey_ = vh;
    int right = row_x + row_w - vh;
    fav_r_ = {right, row_y, vh, vh};
    right -= g;
    minus_r_ = {row_x, row_y, vh, vh};
    plus_r_ = {right - vh, row_y, vh, vh};
    const int reach_knob = g + knob_h_ / 2, sx = minus_r_.right() + reach_knob;
    vbar_r_ = {sx, row_y + (vh - slider_h_) / 2, std::max(1, plus_r_.x - reach_knob - sx), slider_h_};

    const int above = area_h_ - vh - g;
    const int cap = std::min(320, std::max(max_art_, std::min(w_ / 3, above / 2)));
    const int stack_min = max_art_ + title_h_ + artist_h_ + 3 * g + small_h_ + play_h_;
    wide_ = pictures_ && w_ * 4 > area_h_ * 5 && !(w_ > reach_ && above >= stack_min);
    show_artist_ = true;
    art_r_ = {};
    artist_r_ = {};

    if (!pictures_) {
      // No pictures on this board: the words, the bar and the keys stand together in the middle.
      const int text_w = std::min(w_ - 2 * margin_, reach_), text_x = (w_ - text_w) / 2;
      int stack = title_h_ + artist_h_ + g + small_h_ + g + play_h_;
      show_artist_ = stack <= above;
      if (!show_artist_) stack -= artist_h_;
      const bool with_times = stack <= above;
      if (!with_times) stack -= small_h_ - bar_h_;
      int y = std::max(0, (above - stack) / 2);
      title_r_ = {text_x, y, text_w, title_h_};
      y += title_h_;
      if (show_artist_) {
        artist_r_ = {text_x, y, text_w, artist_h_};
        y += artist_h_;
      }
      y += g;
      y += bar_row(text_x, text_w, y, with_times);
      key_row(0, w_, y + g);
    } else if (!wide_) {
      // Standing up: the cover on top, then the words, the bar and the keys, all centred.
      const int keys_y = above - play_h_;
      const int stack = title_h_ + artist_h_ + g + small_h_ + g;
      const int art = std::max(32, std::min(cap, keys_y - g - stack - g));
      const int text_w = std::min(w_ - 2 * margin_, reach_), text_x = (w_ - text_w) / 2;
      const int stack_y = keys_y - g - stack;
      art_r_ = {(w_ - art) / 2, std::max(0, (stack_y - g - art) / 2), art, art};
      title_r_ = {text_x, stack_y, text_w, title_h_};
      artist_r_ = {text_x, title_r_.bottom(), text_w, artist_h_};
      bar_row(text_x, text_w, artist_r_.bottom() + g, true);
      key_row(0, w_, keys_y);
    } else {
      // Lying down: the cover at the left, a column of words, bar and keys beside it; together in the middle.
      const int row_min = 2 * key_h_ + play_h_ + 2 * min_gap_;
      const int art = std::max(32, std::min({cap, above, w_ - 2 * margin_ - 2 * g - row_min}));
      const int h = g / 2;
      int column = title_h_ + artist_h_ + h + small_h_ + h + play_h_;
      show_artist_ = column <= above;
      if (!show_artist_) column -= artist_h_;
      const bool with_times = column <= above;
      if (!with_times) column -= small_h_ - bar_h_;
      const int w = std::max(1, std::min(w_ - 2 * margin_ - 2 * g - art, reach_));
      art_r_ = {std::max(margin_, (w_ - art - 2 * g - w) / 2), std::max(0, (above - art) / 2), art, art};
      const int x = art_r_.right() + 2 * g;
      int y = std::max(0, std::min(art_r_.y + (art - column) / 2, std::max(0, above - column)));
      title_r_ = {x, y, w, title_h_};
      y += title_h_;
      if (show_artist_) {
        artist_r_ = {x, y, w, artist_h_};
        y += artist_h_;
      }
      y += h;
      y += bar_row(x, w, y, with_times);
      key_row(x, w, y + h);
    }
    return show_artist_;
  }

  void refresh() {
    const std::string note = idle_note(owner_, entity_, player_);
    live_ = note.empty();
    std::string line = live_ && show_artist_ ? byline(player_, Font::BODY_LARGE) : "";
    if (line == player_.title) line.clear();
    ui::set_text(note_, note);
    ui::set_text(title_, live_ ? player_.title : "");
    ui::set_text(artist_, line);
    reveal(note_, !live_);
    reveal(title_, live_ && !player_.title.empty());
    reveal(artist_, !line.empty());

    const bool volume_known = live_ && player_.volume >= 0 && player_.has(feature::VOLUME_STEP | feature::VOLUME_SET);
    auto pad = [&](Role r) -> Pad & { return pads_[static_cast<int>(r)]; };
    pad(Role::PREVIOUS).face(glyph::PREVIOUS, theme::KEY, theme::INK);
    pad(Role::PREVIOUS).show(live_ && player_.may(feature::PREVIOUS));
    pad(Role::PLAY).face(player_.running() ? glyph::PAUSE : glyph::PLAY, theme::ACCENT, theme::ON_ACCENT);
    pad(Role::PLAY).show(live_ && player_.may(feature::PAUSE | feature::PLAY));
    pad(Role::NEXT).face(glyph::NEXT, theme::KEY, theme::INK);
    pad(Role::NEXT).show(live_ && player_.may(feature::NEXT));
    pad(Role::SHUFFLE).face(glyph::SHUFFLE, theme::KEY, player_.shuffle == 1 ? theme::ACCENT : theme::MUTED, true);
    pad(Role::SHUFFLE).show(live_ && sides_ && player_.shuffle >= 0 && player_.has(feature::SHUFFLE_SET));
    reveal(dot_, pad(Role::SHUFFLE).on && player_.shuffle == 1);
    const bool repeating = !player_.repeat.empty() && player_.repeat != "off";
    pad(Role::REPEAT).face(player_.repeat == "one" ? glyph::REPEAT_ONCE : glyph::REPEAT, theme::KEY,
                           repeating ? theme::ACCENT : theme::MUTED, true);
    pad(Role::REPEAT).show(live_ && sides_ && !player_.repeat.empty() && player_.has(feature::REPEAT_SET));
    pad(Role::VOLUME_DOWN).face(player_.muted ? glyph::VOLUME_MUTED : glyph::VOLUME_DOWN, theme::KEY, theme::INK);
    pad(Role::VOLUME_DOWN).show(volume_known);
    pad(Role::VOLUME_UP).face(glyph::VOLUME_UP, theme::KEY, theme::INK);
    pad(Role::VOLUME_UP).show(volume_known);
    pad(Role::FAVORITES).face(glyph::FAVORITES, theme::KEY, theme::INK);
    pad(Role::FAVORITES).show(live_ && !player_.favorites.empty());

    volume_shown_ = live_ && player_.volume >= 0 && player_.has(feature::VOLUME_SET);
    volume_.show(volume_shown_);
    if (volume_shown_) {
      volume_.set(player_.volume);
      volume_.tone(player_.muted ? Tone::BUSY : Tone::NORMAL);
    }

    // A track without a length is a stream (radio): an empty bar and "Live" where the time stands.
    stream_ = live_ && player_.has_track() && player_.duration <= 0;
    progress_shown_ = live_ && (player_.duration > 0 || stream_);
    progress_.show(progress_shown_, !stream_);
    reveal(elapsed_, progress_shown_ && times_on_);
    reveal(total_, progress_shown_ && times_on_);
    paint_progress();
  }

  float position() const { return seeking_ ? seek_to_ : player_.now(); }

  void paint_progress() {
    if (!progress_shown_) return;
    if (stream_) {
      progress_.set(0.0f);
      if (times_on_) {
        const char *word = owner_->text("live");
        ui::set_text(elapsed_, word[0] ? word : "Live");
        ui::set_text(total_, "");
      }
      return;
    }
    const float pos = position();
    progress_.set(player_.duration > 0 ? pos / player_.duration : 0.0f);
    if (times_on_) {
      ui::set_text(elapsed_, clock_text(pos));
      ui::set_text(total_, clock_text(player_.duration));
    }
  }

  void seek(float fraction) {
    if (entity_.empty() || !(player_.duration > 0) || !player_.has(feature::SEEK)) return;
    seek_to_ = std::max(0.0f, std::min(1.0f, fraction)) * player_.duration;
    seeking_ = true;
    seek_until_ = esphome::millis() + SEEK_HOLD_MS;
    JsonDocument d;
    d["seek_position"] = seek_to_;
    tessera::action("media_player.media_seek", entity_, d);
    paint_progress();
  }

  void set_volume(float fraction) {
    if (entity_.empty() || !player_.has(feature::VOLUME_SET)) return;
    const float f = std::max(0.0f, std::min(1.0f, fraction));
    tessera::wish(entity_, Wish::VOLUME, std::to_string(static_cast<int>(f * 100.0f + 0.5f)));
  }

  void open_favorites() {
    if (player_.favorites.empty()) return;
    SonosMediaCard *owner = owner_;
    const std::string entity = entity_, active = player_.source;
    const std::vector<std::string> names = player_.favorites;
    tessera::show_popup(
        owner_, [owner, entity, names, active]() { return new FavoritesList(owner, entity, names, active); },
        tessera::PopupWidth::WIDE);
  }

  SonosMediaCard *owner_;
  Player player_;
  Art art_;
  Ground ground_;
  Meter progress_, volume_;
  Pad pads_[8];
  lv_obj_t *dot_ = nullptr;
  std::string entity_;
  Box art_r_, title_r_, artist_r_, bar_r_, elapsed_r_, total_r_;
  Box prev_r_, play_r_, next_r_, shuffle_r_, repeat_r_, minus_r_, plus_r_, fav_r_, vbar_r_;
  int w_ = 0, h_ = 0, area_h_ = 0, vol_row_y_ = 0, vkey_ = 0, reach_ = 0;
  int key_h_ = 0, play_h_ = 0, side_h_ = 0, key_gap_ = 0, min_gap_ = 0, gap_ = 0, margin_ = 0, max_art_ = 0;
  int bar_h_ = 0, slider_h_ = 0, knob_h_ = 0, seek_knob_ = 0, time_w_ = 0;
  int title_h_ = 0, artist_h_ = 0, small_h_ = 0;
  bool pictures_ = false, wide_ = false, sides_ = false, times_on_ = true, show_artist_ = true;
  bool live_ = false, stream_ = false, progress_shown_ = false, volume_shown_ = false, seeking_ = false;
  float seek_to_ = 0;
  uint32_t seek_until_ = 0;
  lv_obj_t *title_ = nullptr, *artist_ = nullptr, *note_ = nullptr, *elapsed_ = nullptr, *total_ = nullptr;
};

// ---------------------------------------------------------------------------------------------------- the plugin

void SonosMediaCard::setup() {
  add_tile("player", [this]() { return new SonosTile(this); });
  add_card("player", [this]() { return new SonosCard(this); }, true);
}

void SonosMediaCard::dump_config() { ESP_LOGCONFIG(TAG, "Sonos Media Card"); }

}  // namespace esphome::sonos_media_card
