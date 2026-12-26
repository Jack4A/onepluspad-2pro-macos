// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run run-dp-host.sh to generate DpQmpTables.h and run both sanitized host tests.
// After generating that header in /tmp, the standalone build from this directory is:
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I/tmp dp_d0_host.cpp -o /tmp/dp_d0_host && /tmp/dp_d0_host
#include "DpHotplug.h"
#include "DpQmpPhy.h"
#include "DpStreamMath.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <vector>

using namespace sm8750dp;
using Pattern = DpTrainingPattern;
using Aux = DpAuxStatus;
using Train = DpTrainStatus;
using Edid = EdidStatus;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static constexpr DpTiming k1080p60{148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
static constexpr DpTiming k1440p60{241500, 2560, 160, 48, 32, 1440, 41, 3, 5, true, false};
static constexpr DpTiming k1440p120{497750, 2560, 160, 48, 32, 1440, 85, 3, 5, true, false};
static constexpr DpTiming k4k30{297000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};
static constexpr DpTiming k4k60Rb{533250, 3840, 160, 48, 32, 2160, 62, 3, 5, true, false};
static constexpr DpTiming k4k60Cta{594000, 3840, 560, 176, 88, 2160, 90, 8, 10, true, true};

using Block = std::array<uint8_t, kEdidBlockBytes>;
using Descriptor = std::array<uint8_t, 18>;

static bool sameTiming(const DpTiming &a, const DpTiming &b)
{
  return a.pixelKhz == b.pixelKhz && a.hActive == b.hActive && a.hBlank == b.hBlank &&
         a.hSyncOffset == b.hSyncOffset && a.hSyncWidth == b.hSyncWidth &&
         a.vActive == b.vActive && a.vBlank == b.vBlank &&
         a.vSyncOffset == b.vSyncOffset && a.vSyncWidth == b.vSyncWidth &&
         a.hSyncPositive == b.hSyncPositive && a.vSyncPositive == b.vSyncPositive &&
         a.separateSync == b.separateSync && a.interlaced == b.interlaced;
}

static void seal(uint8_t *block)
{
  uint8_t sum = 0;
  for (size_t i = 0; i < kEdidBlockBytes - 1; ++i) sum = uint8_t(sum + block[i]);
  block[kEdidBlockBytes - 1] = uint8_t(0 - sum);
}

// Encode synthetic DTDs in the EDID 1.4 wire format, with zero borders.
static Descriptor wireDtd(const DpTiming &t)
{
  const uint32_t clock = t.pixelKhz / 10;
  return {uint8_t(clock), uint8_t(clock >> 8), uint8_t(t.hActive), uint8_t(t.hBlank),
          uint8_t((t.hActive >> 8) << 4 | (t.hBlank >> 8)), uint8_t(t.vActive), uint8_t(t.vBlank),
          uint8_t((t.vActive >> 8) << 4 | (t.vBlank >> 8)), uint8_t(t.hSyncOffset), uint8_t(t.hSyncWidth),
          uint8_t((t.vSyncOffset & 15) << 4 | (t.vSyncWidth & 15)),
          uint8_t((t.hSyncOffset >> 8) << 6 | (t.hSyncWidth >> 8) << 4 |
                  (t.vSyncOffset >> 4) << 2 | (t.vSyncWidth >> 4)),
          0, 0, 0, 0, 0,
          uint8_t((t.separateSync ? 0x18 : 0) | (t.hSyncPositive ? 2 : 0) |
                  (t.vSyncPositive ? 4 : 0) | (t.interlaced ? 0x80 : 0))};
}

static void putDtd(Block &block, size_t offset, const DpTiming &timing)
{
  const auto dtd = wireDtd(timing);
  std::copy(dtd.begin(), dtd.end(), block.begin() + offset);
}

static Block baseBlock(const DpTiming &preferred, uint8_t extensions = 0)
{
  Block block{0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
  constexpr uint16_t pnp = (20 << 10) | (19 << 5) | 20; // synthetic TST
  block[8] = uint8_t(pnp >> 8);
  block[9] = uint8_t(pnp);
  block[10] = 0x34;
  block[11] = 0x12;
  block[16] = 1;
  block[17] = 36;
  block[18] = 1;
  block[19] = 4;
  block[20] = 0xa5;  // digital DisplayPort, 8 bpc
  block[21] = 60;
  block[22] = 34;
  block[23] = 120;
  block[24] = 0x02;
  std::fill(block.begin() + 38, block.begin() + 54, 1); // unused standard timings
  putDtd(block, 54, preferred);
  for (size_t offset = 72; offset <= 108; offset += 18) block[offset + 3] = 0x10; // dummy descriptors
  block[126] = extensions;
  seal(block.data());
  return block;
}

static std::vector<uint8_t> wireEdid(std::initializer_list<Block> blocks)
{
  std::vector<uint8_t> bytes;
  for (const auto &block : blocks) bytes.insert(bytes.end(), block.begin(), block.end());
  return bytes;
}

static std::vector<uint8_t> multiBlockEdid()
{
  auto base = baseBlock(k4k60Rb, 3);
  putDtd(base, 72, k1440p60);
  seal(base.data());
  Block cta{2, 3, 12, 2, 0x23, 0x09, 0x07, 0x07, 0x43, 97, 95, 0x90};
  putDtd(cta, 12, k1080p60);
  seal(cta.data());
  // A duplicate VIC, a valid extended VIC, and one near the native-flag boundary.
  Block cta2{2, 3, 8, 2, 0x43, 16, 193, 192};
  seal(cta2.data());
  Block otherExtension{0xf0, 2, 2}; // opaque block map
  seal(otherExtension.data());
  return wireEdid({base, cta, cta2, otherExtension});
}

static void testEdidTimings()
{
  EdidInfo info;
  for (const auto &mode : {k1080p60, k1440p60, k4k60Rb}) {
    const auto block = baseBlock(mode);
    CHECK(parseEdid(block.data(), block.size(), info) == Edid::Ok);
    CHECK(std::strcmp(info.manufacturer, "TST") == 0 && info.productCode == 0x1234);
    CHECK(info.widthMm == 600 && info.heightMm == 340);
    CHECK(info.extensionCount == 0 && info.modeCount == 1);
    CHECK(sameTiming(info.modes[0].timing, mode));
  }
  for (const auto &size : {std::array{0, 0}, std::array{79, 0}, std::array{0, 79}}) {
    auto block = baseBlock(k1080p60);
    block[21] = uint8_t(size[0]);
    block[22] = uint8_t(size[1]);
    seal(block.data());
    CHECK(parseEdid(block.data(), block.size(), info) == Edid::Ok && !info.widthMm && !info.heightMm);
  }
  constexpr DpTiming wideSync{400000, 2048, 1300, 390, 511, 1024, 300, 42, 33, false, true, true, true};
  const auto block = baseBlock(wideSync);
  CHECK(parseEdid(block.data(), block.size(), info) == Edid::Ok);
  CHECK(sameTiming(info.modes[0].timing, wideSync));

  const auto bytes = multiBlockEdid();
  CHECK(parseEdid(bytes.data(), bytes.size(), info) == Edid::Ok);
  CHECK(info.extensionCount == 3 && info.modeCount == 6);
  CHECK(info.hasVic(16) && info.nativeVic(16) && info.hasVic(64) && info.nativeVic(64));
  CHECK(info.hasVic(193) && !info.nativeVic(193) && !info.hasVic(0) && !info.hasVic(255));
  CHECK(!info.nativeVic(97) && info.modes[3].vic == 97 && info.modes[4].vic == 95 && info.modes[5].vic == 16);
  CHECK(sameTiming(info.modes[0].timing, k4k60Rb) && sameTiming(info.modes[1].timing, k1440p60));
  CHECK(!info.modes[2].vic && sameTiming(info.modes[2].timing, k1080p60));
  CHECK(sameTiming(info.modes[3].timing, k4k60Cta) && sameTiming(info.modes[4].timing, k4k30));
  CHECK(sameTiming(info.modes[5].timing, k1080p60));

  auto fullBase = baseBlock(k1080p60, 3);
  for (size_t offset = 72; offset <= 108; offset += 18) putDtd(fullBase, offset, k1440p60);
  seal(fullBase.data());
  Block fullCta{2, 3, 13, 2, 0x48, 16, 93, 94, 95, 97, 98, 105, 107};
  for (size_t offset = 13; offset <= 103; offset += 18) putDtd(fullCta, offset, k4k30);
  seal(fullCta.data());
  const auto full = wireEdid({fullBase, fullCta, fullCta, fullCta});
  CHECK(parseEdid(full.data(), full.size(), info) == Edid::Ok && info.modeCount == EdidInfo::kMaxModes);

  for (const uint8_t revision : {1, 2, 3}) {
    Block cta{2, revision, 4};
    putDtd(cta, 4, k1440p60);
    seal(cta.data());
    const auto combined = wireEdid({baseBlock(k1080p60, 1), cta});
    CHECK(parseEdid(combined.data(), combined.size(), info) == Edid::Ok);
    CHECK(info.modeCount == 2 && sameTiming(info.modes[1].timing, k1440p60));
  }
  Block emptyCta{2, 3, 0};
  seal(emptyCta.data());
  const auto empty = wireEdid({baseBlock(k1080p60, 1), emptyCta});
  CHECK(parseEdid(empty.data(), empty.size(), info) == Edid::Ok && info.modeCount == 1);
}

static void testMalformedEdid()
{
  const auto good = multiBlockEdid();
  EdidInfo info;
  CHECK(parseEdid(good.data(), good.size(), info) == Edid::Ok);
  CHECK(parseEdid(nullptr, good.size(), info) == Edid::InvalidSize && !info.modeCount);
  CHECK(parseEdid(good.data(), std::numeric_limits<size_t>::max(), info) == Edid::InvalidSize);
  // Test exact short buffers, so a stray read crosses the ASan allocation boundary.
  for (size_t length = 0; length < good.size(); ++length) {
    const std::vector<uint8_t> shortEdid(good.begin(), good.begin() + length);
    CHECK(parseEdid(shortEdid.data(), shortEdid.size(), info) == Edid::InvalidSize);
  }
  auto oversized = good;
  oversized.resize(5 * kEdidBlockBytes);
  oversized[126] = 4;
  seal(oversized.data());
  CHECK(parseEdid(oversized.data(), oversized.size(), info) == Edid::InvalidSize);

  auto mutate = [&](size_t offset, uint8_t value, Edid expected) {
    auto bytes = good;
    bytes[offset] = value;
    seal(bytes.data() + offset / kEdidBlockBytes * kEdidBlockBytes);
    const Edid status = parseEdid(bytes.data(), bytes.size(), info);
    if (status != expected) {
      std::printf("EDID byte %zu = %#x returned %u, expected %u\n", offset, unsigned(value), unsigned(status), unsigned(expected));
      ++failures;
    }
    if (status != Edid::Ok) CHECK(!info.modeCount && !info.manufacturer[0] && !info.extensionCount);
  };
  mutate(1, 0x00, Edid::BadHeader);
  mutate(19, 2, Edid::UnsupportedVersion);
  mutate(19, 3, Edid::Ok);
  mutate(8, 0xff, Edid::BadManufacturer);
  mutate(126, 255, Edid::InvalidSize);
  mutate(126, 0, Edid::InvalidSize);
  mutate(54 + 9, 0, Edid::BadTiming); // zero sync width
  mutate(54 + 8, 250, Edid::BadTiming); // sync beyond blanking
  for (size_t block = 0; block < good.size(); block += kEdidBlockBytes) {
    auto bytes = good;
    bytes[block + 127] ^= 1;
    CHECK(parseEdid(bytes.data(), bytes.size(), info) == Edid::BadChecksum);
  }
  auto zeroClock = baseBlock(k1080p60);
  zeroClock[54] = zeroClock[55] = 0;
  seal(zeroClock.data());
  CHECK(parseEdid(zeroClock.data(), zeroClock.size(), info) == Edid::BadTiming);
  zeroClock = baseBlock(k1080p60);
  putDtd(zeroClock, 72, k1440p60);
  zeroClock[72] = zeroClock[73] = 0;
  seal(zeroClock.data());
  CHECK(parseEdid(zeroClock.data(), zeroClock.size(), info) == Edid::BadTiming);

  const size_t cta = kEdidBlockBytes;
  mutate(cta, 0, Edid::BadExtension);
  mutate(cta + 1, 0, Edid::BadExtension);
  for (const uint8_t offset : {0, 1, 3, 110, 126, 127, 128, 255})
    mutate(cta + 2, offset, Edid::BadExtension);
  mutate(cta + 2, 13, Edid::BadTiming); // offset inside the first DTD
  mutate(cta + 4, 0x3f, Edid::BadExtension); // DBC length crosses DTD boundary
  mutate(cta + 8, 0, Edid::BadExtension); // nonzero bytes after padding
  mutate(cta + 9, 0x80, Edid::Ok); // reserved SVD
  mutate(cta + 12 + 9, 0, Edid::BadTiming);
  mutate(cta + 126, 1, Edid::Ok); // what follows the last DTD

  // Exercise checksum-valid corruptions as well as arbitrary bytes and lengths.
  uint32_t random = 0x6bbf29a1;
  auto next = [&]() {
    random ^= random << 13;
    random ^= random >> 17;
    random ^= random << 5;
    return random;
  };
  for (unsigned iteration = 0; iteration < 5000; ++iteration) {
    std::vector<uint8_t> bytes(next() % (kEdidMaxBytes + 17));
    for (uint8_t &byte : bytes) byte = uint8_t(next());
    CHECK(parseEdid(bytes.data(), bytes.size(), info) != Edid::Ok);
    bytes = good;
    for (unsigned change = 0; change < 8; ++change) {
      const size_t offset = next() % bytes.size();
      bytes[offset] = uint8_t(next());
    }
    for (size_t offset = 0; offset < bytes.size(); offset += kEdidBlockBytes) seal(bytes.data() + offset);
    if (parseEdid(bytes.data(), bytes.size(), info) == Edid::Ok) {
      CHECK(info.modeCount > 0 && info.modeCount <= EdidInfo::kMaxModes);
      CHECK(validDpTiming(info.modes[0].timing));
    } else {
      CHECK(!info.modeCount);
    }
  }
}

static void testHdmiVsdb()
{
  const auto base = baseBlock(k1080p60, 1);
  EdidInfo info;
  auto parse = [&](Block cta) {
    seal(cta.data());
    const auto bytes = wireEdid({base, cta});
    return parseEdid(bytes.data(), bytes.size(), info);
  };
  for (uint8_t latency : {0x00, 0x80, 0xc0}) {
    const unsigned video = latency == 0 ? 8 : latency == 0x80 ? 10 : 12;
    const unsigned length = video + 6;
    Block cta{2, 3, uint8_t(5 + length + 4), 0};
    cta[4] = uint8_t(0x60 | length);
    cta[5] = 0x03;
    cta[6] = 0x0c;
    cta[8] = 0x10; // CEC physical address 1.0.0.0
    cta[12] = uint8_t(0x20 | latency);
    cta[5 + video + 1] = 4 << 5;
    for (uint8_t i = 1; i <= 4; ++i) cta[5 + video + 1 + i] = i;
    cta[5 + length] = 0x43;
    cta[6 + length] = 95; // deduplicate the CTA equivalent of HDMI VIC 1
    cta[7 + length] = 0x90;
    cta[8 + length] = 0xe1; // extended VIC 225, no native flag
    CHECK(parse(cta) == Edid::Ok && info.modeCount == 6 && info.hdmiVicBits == 15);
    CHECK(info.nativeVic(16) && !info.nativeVic(33) && info.hasVic(225));
    CHECK(info.modes[1].vic == 95 && sameTiming(info.modes[1].timing, k4k30));
    CHECK(info.modes[2].vic == 94 && info.modes[2].timing.hSyncOffset == 1056);
    CHECK(info.modes[3].vic == 93 && info.modes[3].timing.hSyncOffset == 1276);
    CHECK(info.modes[4].vic == 98 && info.modes[4].timing.hActive == 4096);

    auto bad = cta;
    bad[5 + video + 1] |= 1; // stereo length would run into the next block
    CHECK(parse(bad) == Edid::BadExtension && !info.hdmiVicBits && !info.modeCount);
    bad = cta;
    bad[5 + video + 2] = 5;
    CHECK(parse(bad) == Edid::BadExtension);
    bad = cta;
    bad[12] = 0x60; // interlaced latency without progressive latency
    CHECK(parse(bad) == Edid::BadExtension);
  }
  CHECK(parse(Block{2, 3, 10, 0, 0x65, 0x03, 0x0c, 0, 0x10, 0}) == Edid::Ok && !info.hdmiVicBits);
  CHECK(parse(Block{2, 3, 8, 0, 0x63, 0xd8, 0x5d, 0xc4}) == Edid::Ok && !info.hdmiVicBits);
  CHECK(parse(Block{2, 3, 9, 0, 0x64, 0x03, 0x0c, 0, 0x10}) == Edid::BadExtension);
  CHECK(parse(Block{2, 3, 13, 0, 0x68, 0x03, 0x0c, 0, 0x10, 0, 0, 0, 0x20}) == Edid::BadExtension);
  CHECK(parse(Block{2, 2, 6, 0, 0x41, 16}) == Edid::BadExtension);
}

static void sealDisplayId(Block &block)
{
  const size_t end = 5 + size_t(block[2]);
  uint8_t checksum = 0;
  for (size_t i = 1; i < end; ++i) checksum -= block[i];
  block[end] = checksum;
  seal(block.data());
}

static Block displayIdTimingBlock(bool type7)
{
  Block block{0x70, uint8_t(type7 ? 0x20 : 0x13), uint8_t(type7 ? 24 : 23), 3, 0,
              uint8_t(type7 ? 0x22 : 0x03), uint8_t(type7 ? 0x12 : 0), uint8_t(type7 ? 21 : 20)};
  // 2560x1440. Type VII adds one byte to the timing stride and uses a 1 kHz clock unit.
  const uint32_t clock = (type7 ? k1440p120.pixelKhz : k1440p60.pixelKhz / 10) - 1;
  block[8] = uint8_t(clock);
  block[9] = uint8_t(clock >> 8);
  block[10] = uint8_t(clock >> 16);
  const uint8_t fields[] = {0xff, 9, 159, 0, 47, 0x80, 31, 0, 0x9f, 5, uint8_t(type7 ? 84 : 40), 0, 2, 0, 4, 0};
  std::copy(std::begin(fields), std::end(fields), block.begin() + 12);
  sealDisplayId(block);
  return block;
}

static void testDisplayId()
{
  EdidInfo info;
  for (uint8_t rev : {3, 4}) {
    for (uint8_t features : {0, 2}) {
      auto b = baseBlock(k1080p60);
      b[19] = rev;
      b[24] = features;
      seal(b.data());
      CHECK(parseEdid(b.data(), b.size(), info) == Edid::Ok && info.modes[0].preferred == (rev == 4 || features != 0));
    }
  }
  const auto base = baseBlock(k1080p60, 1);
  constexpr DpLink link{kDpHbr2Khz, 4};
  auto parse = [&](const Block &displayId) {
    const auto bytes = wireEdid({base, displayId});
    return parseEdid(bytes.data(), bytes.size(), info);
  };
  for (bool type7 : {false, true}) {
    const auto block = displayIdTimingBlock(type7);
    CHECK(parse(block) == Edid::Ok && info.modeCount == 2);
    CHECK(!info.modes[1].vic && info.modes[1].rgb &&
          sameTiming(info.modes[1].timing, type7 ? k1440p120 : k1440p60));
    const auto modes = buildDpExternalModes(info, link, DpPixelFormat::Rgb8);
    CHECK(modes.count == 2 && modes.modes[1].pixelHz == (type7 ? 497750000u : 241500000u));

    CHECK(!info.modes[1].preferred && modes.preferred == 1);
    auto special = block;
    special[11] = 0x80; // Type I preferred, Type VII rev 2 YCbCr 4:2:0
    sealDisplayId(special);
    CHECK(parse(special) == Edid::Ok && info.modes[1].rgb == !type7);
    const auto marked = buildDpExternalModes(info, link, DpPixelFormat::Rgb8);
    CHECK(marked.count == (type7 ? 1u : 2u) && marked.preferred == (type7 ? 0u : 1u));
    if (type7) {
      special[6] = 0x11; // revision 1, same stride
      sealDisplayId(special);
      CHECK(parse(special) == Edid::Ok && info.modes[1].rgb && info.modes[1].preferred);
      CHECK(buildDpExternalModes(info, link, DpPixelFormat::Rgb8).preferred == 1);
      special[6] = block[6];
    }
    special[11] = 0x10; // interlaced
    sealDisplayId(special);
    CHECK(parse(special) == Edid::Ok && info.modes[1].timing.interlaced);
    CHECK(buildDpExternalModes(info, link, DpPixelFormat::Rgb8).count == 1);

    for (uint8_t length : {0, 19, 22, 255}) {
      auto bad = block;
      bad[7] = length;
      sealDisplayId(bad);
      CHECK(parse(bad) == Edid::BadExtension && !info.modeCount);
    }
    auto bad = block;
    bad[12] = bad[13] = 0xff; // hActive = 65536
    sealDisplayId(bad);
    CHECK(parse(bad) == Edid::BadTiming);
    bad = block;
    bad[8] ^= 1;
    seal(bad.data()); // outer checksum passes while the DisplayID checksum fails
    CHECK(parse(bad) == Edid::BadChecksum);
    bad = block;
    bad[126] = 1;
    seal(bad.data());
    CHECK(parse(bad) == Edid::BadExtension);

    Block tile{0x70, block[1], 25, 0, 0, uint8_t(type7 ? 0x28 : 0x12), 0, 22,
               0x80, 0x02, 0x01, 0xcc, 0x7f, 7, 0x6f, 8};
    tile[21] = 'T';
    tile[29] = 42;
    sealDisplayId(tile);
    auto first = block;
    first[4] = 1;
    sealDisplayId(first);
    auto sections = [&](const Block &last) {
      const auto bytes = wireEdid({baseBlock(k1080p60, 2), first, last});
      return parseEdid(bytes.data(), bytes.size(), info);
    };
    CHECK(sections(tile) == Edid::Ok && info.modeCount == 2 && info.tile.multiTile());
    CHECK(info.tile.columns == 49 && info.tile.rows == 3 && info.tile.column == 48 && info.tile.row == 1);
    CHECK(info.tile.width == 1920 && info.tile.height == 2160 && info.tile.singleEnclosure);
    CHECK(info.tile.topologyId[0] == 'T' && info.tile.topologyId[8] == 42);
    CHECK(!buildDpExternalModes(info, link, DpPixelFormat::Rgb8).count);
    tile[7] = 21;
    sealDisplayId(tile);
    CHECK(sections(tile) == Edid::BadExtension && !info.tile.columns && !info.modeCount);
    tile[7] = 22;
    tile[10] = 0x11; // h tile location 49, outside 49 columns
    sealDisplayId(tile);
    CHECK(sections(tile) == Edid::BadExtension);
    CHECK(parse(first) == Edid::BadExtension); // advertised continuation is missing
  }
  Block full{0x70, 0x20, 121, 3, 0, 0x7f, 0, 118}; // checksum at byte 126
  sealDisplayId(full);
  CHECK(parse(full) == Edid::Ok && info.modeCount == 1);
  full[2] = 122;
  seal(full.data());
  CHECK(parse(full) == Edid::BadExtension);
}

static void testModeBudget()
{
  const auto bytes = multiBlockEdid();
  EdidInfo info;
  CHECK(parseEdid(bytes.data(), bytes.size(), info) == Edid::Ok);
  for (const bool fourLanes : {false, true}) {
    const DpLink link{kDpHbr2Khz, fourLanes ? 4u : 2u};
    CHECK(edidModeFits(k4k60Rb, link) == fourLanes && edidModeFits(k4k60Cta, link) == fourLanes);
    for (const auto &mode : {k1440p60, k4k30, k1080p60}) CHECK(edidModeFits(mode, link));
    CHECK(buildDpExternalModes(info, link, DpPixelFormat::Rgb8).modes[0].pixelHz == (fourLanes ? 533250000u : 241500000u));
  }
  CHECK(buildDpExternalModes(info, {kDpRbrKhz, 4}, DpPixelFormat::Rgb8).modes[0].pixelHz == 148500000);
  CHECK(edidModeFits(k1080p60, {kDpRbrKhz, 4}) && !edidModeFits(k1080p60, {kDpRbrKhz, 2}));
  CHECK(!edidModeFits(k1440p60, {kDpRbrKhz, 4}) && !edidModeFits(k4k30, {kDpRbrKhz, 4}));
  CHECK(!edidModeFits(k4k60Rb, {kDpHbrKhz, 4}));
  CHECK(!buildDpExternalModes(info, {kDpRbrKhz, 1}, DpPixelFormat::Rgb8).count);
  CHECK(edidModeFits(k1080p60, {kDpHbr3Khz, 4}) && !edidModeFits(k1080p60, {kDpHbr2Khz, 3}));

  Block cta{2, 3, 8, 1, 0x43, 97, 95, 16};
  seal(cta.data());
  const auto ctaOnlyFallback = wireEdid({baseBlock(k4k60Rb, 1), cta});
  CHECK(parseEdid(ctaOnlyFallback.data(), ctaOnlyFallback.size(), info) == Edid::Ok);
  const DpLink link{kDpHbr2Khz, 2};
  CHECK(buildDpExternalModes(info, link, DpPixelFormat::Rgb8).modes[0].pixelHz == 297000000);
}

using StatusBytes = std::array<uint8_t, 6>;
static constexpr StatusBytes kCrOk{0x11, 0x11};
static constexpr StatusBytes kEqOk{0x77, 0x77, 1};
static constexpr StatusBytes kCrPending{};

struct Script {
  DpLink link;
  std::vector<StatusBytes> cr{kCrOk};
  std::vector<StatusBytes> eq{kEqOk};
};

struct Fault {
  bool isWrite;
  uint32_t addr;
  Pattern pattern;
  Aux result;
  size_t size = 0;
  bool used = false;
};

// The sink checks wire transactions and indexes each scripted status by link,
// training phase, and poll. A short status ACK is represented explicitly.
struct Sink {
  explicit Sink(std::initializer_list<Script> attempts) : script(attempts) {}

  std::vector<Script> script;
  std::array<uint8_t, 16> caps{0x14, 0x14, 0xc4, 0x01, 0, 0, 1};
  std::array<uint8_t, 16> extendedCaps{};
  std::vector<Fault> faults;
  std::vector<Pattern> patterns;
  std::vector<DpDrive> drives;
  std::vector<unsigned> delays;
  Pattern current = Pattern::Disabled;
  size_t attempt = 0, polls = 0;
  unsigned reads = 0, writes = 0, disableWrites = 0;
  bool failPhy = false;

  Aux inject(bool isWrite, uint32_t addr, size_t size)
  {
    for (auto &fault : faults) {
      if (fault.isWrite == isWrite && fault.addr == addr && fault.pattern == current &&
          (!fault.size || fault.size == size) && !fault.used) {
        fault.used = true;
        return fault.result;
      }
    }
    return Aux::Ack;
  }

  Aux auxRead(uint32_t addr, uint8_t *data, size_t size)
  {
    ++reads;
    if (const auto fault = inject(false, addr, size); fault != Aux::Ack) return fault;
    if (addr == 0 && size == caps.size()) {
      std::copy(caps.begin(), caps.end(), data);
      return Aux::Ack;
    }
    if (addr == 0x2200 && size == extendedCaps.size()) {
      CHECK(caps[14] & 0x80);
      std::copy(extendedCaps.begin(), extendedCaps.end(), data);
      return Aux::Ack;
    }
    if (addr == 0x202 && size == 6 && attempt && attempt <= script.size()) {
      const auto &step = script[attempt - 1];
      const auto &responses = current == Pattern::Tps1 ? step.cr : step.eq;
      if (polls < responses.size()) {
        const auto &response = responses[polls++];
        std::copy(response.begin(), response.end(), data);
        return Aux::Ack;
      }
    }
    CHECK(false && "unexpected AUX read or excessive polls");
    return Aux::IoError;
  }

  Aux auxWrite(uint32_t addr, const uint8_t *data, size_t size)
  {
    ++writes;
    if (addr == 0x102 && size == 1 && data[0] == 0) ++disableWrites;
    if (const auto fault = inject(true, addr, size); fault != Aux::Ack) return fault;
    if (addr == 0x100 && size == 2 && attempt < script.size()) {
      const DpLink link = script[attempt++].link;
      CHECK(uint32_t(data[0]) * 27000 == link.rateKhz);
      CHECK((data[1] & 0x1f) == link.lanes && (data[1] & 0x80) == (caps[2] & 0x80));
      return Aux::Ack;
    }
    if (addr == 0x107 && size == 2) {
      CHECK(data[0] == (caps[3] & 1 ? 0x10 : 0) && data[1] == 1);
      return Aux::Ack;
    }
    if (addr == 0x102 && size == 1 && data[0] == 0) return Aux::Ack;
    if ((addr == 0x102 || addr == 0x103) && attempt && !drives.empty()) {
      const auto link = script[attempt - 1].link;
      size_t firstLane = 0;
      if (addr == 0x102 && size) {
        const uint8_t encoded[] = {0, 0x21, 0x22, 0x23, 7};
        CHECK(data[0] == encoded[unsigned(current)]);
        firstLane = 1;
      }
      CHECK(size == firstLane + link.lanes);
      const auto [swing, pre] = drives.back();
      const unsigned laneSet = swing | (swing == 3 ? 4 : 0) | (pre << 3) | (pre == 3 - swing ? 32 : 0);
      for (size_t i = firstLane; i < size; ++i) CHECK(data[i] == laneSet);
      return Aux::Ack;
    }
    CHECK(false && "unexpected AUX write");
    return Aux::IoError;
  }

  bool setPhy(uint32_t rate, unsigned lanes, bool enhanced, unsigned swing, unsigned pre)
  {
    CHECK(enhanced == bool((caps[14] & 0x80 && extendedCaps[0] >= caps[0] ? extendedCaps : caps)[2] & 0x80));
    DpQmpPhySettings phy;
    CHECK(validDpLink({rate, lanes}) && lookupDpQmpPhy(rate, {swing, pre}, phy));
    const size_t nextAttempt = current == Pattern::Disabled ? attempt : attempt - 1;
    CHECK(nextAttempt < script.size());
    if (nextAttempt < script.size()) {
      CHECK(rate == script[nextAttempt].link.rateKhz && lanes == script[nextAttempt].link.lanes);
    }
    if (current == Pattern::Disabled) CHECK(!swing && !pre);
    drives.push_back({swing, pre});
    return !failPhy;
  }

  void setPattern(Pattern pattern)
  {
    current = pattern;
    patterns.push_back(pattern);
    polls = 0;
  }

  void delayUs(unsigned delay) { delays.push_back(delay); }
};

static void testTrainSuccess()
{
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.auxStatus == Aux::Ack && result.attempts == 1);
    CHECK(result.link.rateKhz == kDpHbr2Khz && result.link.lanes == 4);
    CHECK(result.enhancedFraming && result.downspread);
    CHECK((sink.patterns == std::vector{Pattern::Tps1, Pattern::Tps3, Pattern::Disabled}));
    CHECK((sink.delays == std::vector{100u, 400u}));
    CHECK(sink.reads == 3 && sink.writes == 5 && sink.disableWrites == 1);
  }
  {
    StatusBytes requestSwing3{0x11, 0x01, 0, 0, 0x0e, 0x03}; // lane 3 lacks CR, lane 0 asks (2,3), lane 2 swing 3
    StatusBytes requestEq{0x77, 0x77, 0, 0, 0x0d};     // EQ bits set but alignment pending
    Sink sink{{{kDpHbr2Khz, 4},
               {kCrPending, kCrPending, kCrPending, requestSwing3, kCrOk},
               {requestEq, kEqOk}}};
    CHECK(trainDpLink(sink, 4).status == Train::Trained);
    CHECK((sink.drives == std::vector<DpDrive>{{0, 0}, {3, 0}, {1, 2}}));
    CHECK(sink.delays.size() == 7);
  }
  {
    Sink sink{{{kDpHbr3Khz, 2}, {{0x11}}, {{0x77, 0, 1}}}};
    sink.caps = {0x12, 0x0a, 0x84, 0, 0, 0, 1};
    sink.caps[14] = 0xff; // base interval is superseded by the extended block
    sink.extendedCaps = {0x14, 0x1e, 0x84, 0x80, 0, 0, 1};
    sink.extendedCaps[14] = 2;
    const auto result = trainDpLink(sink, 2);
    CHECK(result.status == Train::Trained && result.link.rateKhz == kDpHbr3Khz && result.link.lanes == 2);
    CHECK(!result.downspread && (sink.patterns == std::vector{Pattern::Tps1, Pattern::Tps4, Pattern::Disabled}));
    CHECK((sink.delays == std::vector{100u, 8000u}) && sink.reads == 4);
  }
  {
    Sink sink{{{kDpRbrKhz, 1}, {{1}}, {{7, 0, 1}}}};
    sink.caps[0] = 0x11;
    sink.caps[1] = 0x06;
    sink.caps[2] = 1;
    sink.caps[14] = 1;
    CHECK(trainDpLink(sink, 4).status == Train::Trained &&
          (sink.patterns == std::vector{Pattern::Tps1, Pattern::Tps2, Pattern::Disabled}));
    CHECK((sink.delays == std::vector{4000u, 4000u}));
  }
}

static void testTrainFallback()
{
  const std::vector<StatusBytes> noCr(4, kCrPending);
  const std::vector<StatusBytes> noEq(6, StatusBytes{0x33, 0x33, 1}); // symbol lock absent
  {
    Sink sink{{{kDpHbr2Khz, 4}, noCr}, {{kDpHbrKhz, 4}, noCr}, {{kDpRbrKhz, 4}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.attempts == 3 && result.link.rateKhz == kDpRbrKhz);
    CHECK(sink.delays.size() == 10 && sink.disableWrites == 3);
  }
  {
    Sink sink{{{kDpHbr2Khz, 1}, {kCrOk}, noEq}, {{kDpHbrKhz, 1}}};
    const auto result = trainDpLink(sink, 1);
    CHECK(result.status == Train::Trained && result.attempts == 2 && result.link.rateKhz == kDpHbrKhz);
    CHECK(sink.delays.size() == 9 && sink.disableWrites == 2);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}, noCr}, {{kDpHbrKhz, 4}, noCr}, {{kDpRbrKhz, 4}, noCr},
              {{kDpHbr2Khz, 2}, noCr}, {{kDpHbrKhz, 2}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.attempts == 5);
    CHECK(result.link.rateKhz == kDpHbrKhz && result.link.lanes == 2 && sink.delays.size() == 18);
    CHECK(sink.disableWrites == 5 && sink.current == Pattern::Disabled);
  }
  {
    Sink sink{};
    for (unsigned lanes : {4, 2, 1})
      for (uint32_t rate : {kDpHbr2Khz, kDpHbrKhz, kDpRbrKhz})
        sink.script.push_back({{rate, lanes}, noCr});
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::ClockRecoveryFailed && result.attempts == 9);
    CHECK(result.link.rateKhz == kDpRbrKhz && result.link.lanes == 1 && sink.delays.size() == 36);
    CHECK(sink.disableWrites == 9 && sink.current == Pattern::Disabled);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}, {kCrOk}, {{0x77, 0x07, 1}}}, {{kDpHbrKhz, 4}}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::Trained && result.attempts == 2 && result.link.rateKhz == kDpHbrKhz);
  }
  {
    Sink sink{{{kDpRbrKhz, 1}, {{0, 0, 0, 0, 0x0f}, kCrPending}}};
    sink.caps[1] = 0x06;
    CHECK(trainDpLink(sink, 1).status == Train::ClockRecoveryFailed);
    CHECK((sink.drives == std::vector<DpDrive>{{0, 0}, {3, 0}}));
    CHECK(sink.delays.size() == 2);
  }
  {
    std::vector<StatusBytes> oscillation;
    for (unsigned i = 0; i < 16; ++i) oscillation.push_back({0, 0, 0, 0, uint8_t((i + 1) % 2)});
    Sink sink{{{kDpRbrKhz, 1}, oscillation}};
    sink.caps[1] = 0x06;
    CHECK(trainDpLink(sink, 1).status == Train::ClockRecoveryFailed);
    CHECK(sink.delays.size() == 16 && sink.disableWrites == 1);
  }
}

static void testTrainErrors()
{
  DpReceiverCaps caps;
  std::array<uint8_t, 16> bytes{0x14, 0x14, 4};
  CHECK(parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
  CHECK(caps.revision == 0x14 && caps.maxRateKhz == kDpHbr2Khz && caps.maxLanes == 4);
  CHECK(!parseDpReceiverCaps(nullptr, bytes.size(), caps));
  CHECK(!parseDpReceiverCaps(bytes.data(), 15, caps));
  for (const auto field : {0, 1, 2, 14}) {
    auto bad = bytes;
    bad[field] = 0xff;
    if (field == 0) bad[field] = 0;
    CHECK(!parseDpReceiverCaps(bad.data(), bad.size(), caps) && !caps.maxRateKhz);
  }
  {
    Sink sink{};
    CHECK(trainDpLink(sink, 3).status == Train::InvalidPinLanes && !sink.reads);
    sink.caps[2] = 3;
    CHECK(trainDpLink(sink, 4).status == Train::InvalidCaps && !sink.writes);
  }
  for (const auto &fault : {Fault{false, 0, Pattern::Disabled, Aux::Nack},
                            Fault{true, 0x100, Pattern::Disabled, Aux::Timeout},
                            Fault{true, 0x107, Pattern::Disabled, Aux::Nack},
                            Fault{true, 0x102, Pattern::Tps1, Aux::Nack},
                            Fault{false, 0x202, Pattern::Tps1, Aux::ShortTransfer},
                            Fault{false, 0x202, Pattern::Tps3, Aux::Timeout}}) {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.faults.push_back(fault);
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == fault.result && result.attempts <= 1);
    CHECK(sink.current == Pattern::Disabled && sink.faults[0].used);
    CHECK(sink.disableWrites == unsigned(fault.pattern != Pattern::Disabled));
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.faults = {{false, 0x202, Pattern::Tps1, Aux::Timeout}, {true, 0x102, Pattern::Tps1, Aux::Nack, 1}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == Aux::Timeout);
    CHECK(sink.current == Pattern::Disabled && sink.disableWrites == 1 && sink.faults[1].used);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.faults = {{true, 0x102, Pattern::Tps3, Aux::Nack, 1}};
    const auto result = trainDpLink(sink, 4);
    CHECK(result.status == Train::AuxError && result.auxStatus == Aux::Nack);
    CHECK(sink.current == Pattern::Disabled && sink.disableWrites == 1 && sink.faults[0].used);
  }
  {
    Sink sink{{{kDpHbr2Khz, 4}}};
    sink.failPhy = true;
    CHECK(trainDpLink(sink, 4).status == Train::PhyError && !sink.writes);
  }
}

static void testReceiverCaps()
{
  DpReceiverCaps caps;
  constexpr uint8_t rates[] = {0x06, 0x0a, 0x14, 0x1e};
  constexpr uint32_t clocks[] = {162000, 270000, 540000, 810000};
  for (uint8_t revision : {0x11, 0x12, 0x13, 0x14}) {
    for (unsigned r = 0; r < std::size(rates); ++r) {
      for (uint8_t lanes : {1, 2, 4}) {
        std::array<uint8_t, 16> bytes{revision, rates[r], uint8_t(0xe0 | lanes), 0x81, 0, 0x15, 1, 0xcf};
        bytes[13] = 0x0f;
        bytes[14] = 4;
        CHECK(parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
        CHECK(caps.revision == revision && caps.maxLanes == lanes && caps.maxRateKhz == clocks[r]);
        CHECK(caps.enhancedFraming && caps.downspread && caps.eqDelayUs == 16000);
        CHECK(caps.crDelayUs == (revision >= 0x14 ? 100u : 16000u));
        const Pattern eq = revision == 0x11 ? Pattern::Tps2 : revision < 0x14 ? Pattern::Tps3 : Pattern::Tps4;
        CHECK(caps.eqPattern == eq);
        CHECK(caps.hasSinkCount() && caps.downstream == DpDownstreamPort::Tmds &&
              caps.downstreamPorts == 15 && caps.detailedPortCaps);
        CHECK(caps.edpAlternateScrambler && caps.edpFramingChange && caps.edpDisplayControl && caps.edpMsaIgnored);
        bytes[5] &= ~1u;
        CHECK(parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
        CHECK(!caps.hasSinkCount() && caps.downstream == DpDownstreamPort::None &&
              !caps.downstreamPorts && !caps.detailedPortCaps);
      }
    }
  }
  for (uint8_t lanes : {0, 3, 5, 8, 31}) {
    const std::array<uint8_t, 16> bytes{0x14, 0x14, lanes};
    CHECK(!parseDpReceiverCaps(bytes.data(), bytes.size(), caps) && !caps.revision && !caps.maxLanes);
  }
  for (uint8_t revision : {0x00, 0x0f, 0x1f, 0xff}) {
    const std::array<uint8_t, 16> bytes{revision, 0x14, 4};
    CHECK(!parseDpReceiverCaps(bytes.data(), bytes.size(), caps));
  }
  const std::array<uint8_t, 16> uhbrOnly{0x20, 0x14, 4, 0, 0, 0, 2};
  CHECK(!parseDpReceiverCaps(uhbrOnly.data(), uhbrOnly.size(), caps));

  Sink stale{{{kDpHbrKhz, 2}}};
  stale.caps[1] = 0x0a;
  stale.caps[14] = 0x80;
  stale.extendedCaps = {0x12, 0x06, 1};
  CHECK(trainDpLink(stale, 2).status == Train::Trained && stale.reads == 4);

  Sink malformed{};
  malformed.caps[14] = 0x80;
  malformed.extendedCaps = {0x14, 0x14, 0};
  CHECK(trainDpLink(malformed, 4).status == Train::InvalidCaps && malformed.reads == 2 && !malformed.writes);
  malformed.faults.push_back({false, 0x2200, Pattern::Disabled, Aux::ShortTransfer});
  const auto result = trainDpLink(malformed, 4);
  CHECK(result.status == Train::AuxError && result.auxStatus == Aux::ShortTransfer && !result.attempts && !malformed.writes);
}

// The words Linux's msm_dp_catalog_ctrl_config_msa and msm_dp_ctrl_calc_tu_parameters write for the same streams.
static void testStreamMath()
{
  const DpFraction uhd = dpPixelFraction(533250, 1350000), qhd = dpPixelFraction(241500, 1350000), whole = dpPixelFraction(675000, 675000);
  CHECK(uhd.m == 79 && uhd.n == 200 && qhd.m == 161 && qhd.n == 900 && whole.m == whole.n);
  const DpMvidNvid msa = dpMvidNvid(uhd, kDpHbr3Khz);
  CHECK(uint64_t(msa.m) * kDpHbr3Khz == uint64_t(533250) * msa.n);
  const DpTransferUnit wide = dpTransferUnit(533250, 3840, 160, kDpHbr3Khz, 2), one = dpTransferUnit(241500, 2560, 160, kDpHbr3Khz, 2);
  CHECK(wide.tu == 0x1f && wide.validBoundary == 0xc0020 && wide.validBoundary2 == 0x23003f);
  CHECK(one.tu == 0x23 && one.validBoundary == 0x260011 && one.validBoundary2 == 0x910021);
}

static void testBandwidthMatrix()
{
  // Each mask is RBR/HBR/HBR2/HBR3 from low to high bit on 1, 2 and 4 lanes.
  constexpr struct {
    DpTiming timing;
    unsigned payload[3];
  } cases[] = {
    {k1080p60, {0xc, 0xe, 0xf}},
    {k1440p120, {0, 0x8, 0xc}},
    {k4k60Rb, {0, 0x8, 0xc}},
    {k4k60Cta, {0, 0, 0xc}},
  };
  constexpr uint32_t rates[] = {kDpRbrKhz, kDpHbrKhz, kDpHbr2Khz, kDpHbr3Khz};
  constexpr uint32_t payloadPerLane[] = {1296000, 2160000, 4320000, 6480000};
  for (unsigned l = 0; l < 3; ++l) {
    const unsigned lanes = 1u << l;
    for (unsigned r = 0; r < std::size(rates); ++r) {
      const DpLink link{rates[r], lanes};
      for (const auto &c : cases) CHECK(dpStreamFits(c.timing, link) == bool((c.payload[l] >> r) & 1));
      auto edge = k1080p60;
      edge.pixelKhz = lanes * payloadPerLane[r] / 24;
      CHECK(dpStreamFits(edge, link));
      ++edge.pixelKhz;
      CHECK(!dpStreamFits(edge, link));
    }
  }
}

static void testExternalModes()
{
  const auto wire = multiBlockEdid();
  EdidInfo edid;
  CHECK(parseEdid(wire.data(), wire.size(), edid) == Edid::Ok);
  constexpr DpLink wide{kDpHbr2Khz, 4}, narrow{kDpHbr2Khz, 2};
  constexpr auto rgb8 = DpPixelFormat::Rgb8;
  const auto full = buildDpExternalModes(edid, wide, rgb8);
  CHECK(full.count == 5 && full.timingId(0) == 1000 && full.timingId(4) == 1004 && !full.timingId(5));
  CHECK(full.modes[0].pixelHz == 533250000 && full.modes[1].pixelHz == 241500000 &&
        full.modes[3].pixelHz == 594000000 && full.modes[4].pixelHz == 297000000);
  CHECK((full.modes[2] == DpExternalTiming{{2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true},
                                          148500000, 60u << 16}));
  CHECK(full.modes[1].refresh16_16 == 3928919);  // 241.5 MHz / (2720 * 1481), rounded to 16.16
  const auto limited = buildDpExternalModes(edid, narrow, rgb8);
  CHECK(limited.count == 3 && limited.modes[0] == full.modes[1] && limited.modes[1] == full.modes[2] &&
        limited.modes[2] == full.modes[4]);
  CHECK(!buildDpExternalModes(edid, {kDpRbrKhz, 1}, rgb8).count);
  CHECK(!buildDpExternalModes(edid, {kDpHbr2Khz, 3}, rgb8).count);
  for (auto format : {DpPixelFormat::Rgb10, DpPixelFormat::Ycbcr420, DpPixelFormat(255)})
    CHECK(!buildDpExternalModes(edid, wide, format).count);

  // VICs can supply the first mode when every DTD falls outside the link budget.
  const auto base = baseBlock(k4k60Rb, 1);
  Block cta{2, 3, 9, 0, 0x44, 95, 105, 97, 16};
  seal(cta.data());
  const auto fallback = wireEdid({base, cta});
  CHECK(parseEdid(fallback.data(), fallback.size(), edid) == Edid::Ok);
  const auto ctaModes = buildDpExternalModes(edid, narrow, rgb8);
  CHECK(ctaModes.count == 2 && ctaModes.modes[0] == full.modes[4] && ctaModes.modes[1] == full.modes[2]);

  edid = {};
  edid.modeCount = 1;
  DpTiming &t = edid.modes[0].timing;
  t = k4k30;
  t.pixelKhz = 360000;   // two HBR2 lanes carry 8.64 Gbit/s
  CHECK(buildDpExternalModes(edid, narrow, rgb8).count == 1);
  ++t.pixelKhz;
  CHECK(!buildDpExternalModes(edid, narrow, rgb8).count);
  t = k4k60Cta;
  ++t.pixelKhz;
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);
  t = {1045229, 3840, 80, 8, 32, 2160, 62, 48, 8, true, false}; // 3840x2160 at 120 Hz, CVT-RB2
  const auto fast = buildDpExternalModes(edid, {kDpHbr3Khz, 4}, rgb8);
  CHECK(edidModeFits(t, {kDpHbr3Khz, 4}) && fast.count == 1 && fast.modes[0].pixelHz == 1045229000);
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);   // four HBR2 lanes cannot carry the full stream
  t = {497750, 2560, 160, 48, 32, 1440, 85, 3, 5, true, false};   // 1440p120: one mixer
  CHECK(buildDpExternalModes(edid, {kDpHbr3Khz, 2}, rgb8).count == 1);
  t = {580000, 5120, 160, 48, 32, 1440, 41, 3, 5, true, false};
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);
  t.hActive = 5122;   // two mixers are 5120 wide
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);

  t = k1080p60;
  t.pixelKhz = 0;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  t.hSyncWidth = 0;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t.hSyncWidth = t.hBlank;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  t.vBlank = UINT16_MAX;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  t.interlaced = true;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t.interlaced = false;
  t.separateSync = false;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);
  t = k1080p60;
  ++t.hActive;
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);
  t = {556750, 4096, 80, 8, 32, 2160, 62, 48, 8, true, false}; // 4096x2160 at 60 Hz, CVT-RB2
  CHECK(buildDpExternalModes(edid, wide, rgb8).count == 1);

  t = {9600, 640, 160, 16, 96, 480, 20, 2, 2}; // 800 * 500 pixels per frame
  CHECK(buildDpExternalModes(edid, wide, rgb8).modes[0].refresh16_16 == (24u << 16));
  t.pixelKhz = 8000;
  CHECK(buildDpExternalModes(edid, wide, rgb8).modes[0].refresh16_16 == (20u << 16));
  t.pixelKhz = 96000;
  CHECK(buildDpExternalModes(edid, wide, rgb8).modes[0].refresh16_16 == (240u << 16));
  t = {300000, 1, 1, 0, 1, 1, 1, 0, 1}; // four pixels a frame: no 16.16 refresh
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);

  edid.modeCount = EdidInfo::kMaxModes;
  for (size_t i = 0; i < edid.modeCount; ++i) {
    edid.modes[i].timing = k1080p60;
    edid.modes[i].timing.pixelKhz -= uint32_t(i / 2);
    edid.modes[i].timing.vSyncPositive = (i & 1) != 0;
  }
  const auto capped = buildDpExternalModes(edid, wide, rgb8);
  CHECK(capped.count == DpExternalModes::kMaxModes && !capped.timingId(capped.count));
  for (size_t i = 0; i < capped.count; ++i) {
    CHECK(capped.modes[i].pixelHz == edid.modes[i].timing.pixelKhz * 1000);
    CHECK(capped.modes[i].vertical.positiveSync == edid.modes[i].timing.vSyncPositive);
  }
  auto &late = edid.modes[edid.modeCount - 1];
  late = edid.modes[1];
  late.preferred = true;
  const auto repeated = buildDpExternalModes(edid, wide, rgb8);
  CHECK(repeated.preferred == 1 && repeated.count == capped.count && repeated.modes[15] == capped.modes[15]);
  late.timing = k1440p60;
  const auto replaced = buildDpExternalModes(edid, wide, rgb8);
  CHECK(replaced.preferred == capped.count - 1 && replaced.modes[replaced.preferred].horizontal.active == 2560);
  edid.modes[edid.modeCount - 2].timing = k1440p60;
  late = {k4k60Cta};
  const auto best = buildDpExternalModes(edid, wide, rgb8);
  CHECK(best.count == capped.count && best.preferred == 15 && best.modes[15].pixelHz == 594000000);
  ++edid.modeCount;
  CHECK(!buildDpExternalModes(edid, wide, rgb8).count);

  edid = {};
  edid.modeCount = 2;
  // A preferred, larger desktop at 30 Hz loses to a smooth one even when both fit.
  edid.modes[0] = {{483665, 5120, 360, 24, 96, 2880, 62, 48, 8}, 0, true, true};
  edid.modes[1] = {k4k60Cta};
  const auto slow = buildDpExternalModes(edid, wide, rgb8);
  CHECK(slow.count == 2 && slow.preferred == 1);
  edid.modes[0].timing.pixelKhz = 967330;
  CHECK(buildDpExternalModes(edid, {kDpHbr3Khz, 4}, rgb8).preferred == 0);
  const auto reduced = buildDpExternalModes(edid, wide, rgb8);
  CHECK(reduced.count == 1 && reduced.modes[0].pixelHz == 594000000);

  // A 3000 x 1600 total raster at 50 Hz, then one kHz below it.
  edid.modes[0] = {{240000, 2720, 280, 88, 44, 1530, 70, 4, 5}};
  edid.modes[1] = {k1440p120, 0, true, true};
  CHECK(buildDpExternalModes(edid, wide, rgb8).preferred == 0);
  --edid.modes[0].timing.pixelKhz;
  CHECK(buildDpExternalModes(edid, wide, rgb8).preferred == 1);
  edid.modes[1].timing.pixelKhz /= 3; // both below 50 Hz: area wins again
  CHECK(buildDpExternalModes(edid, wide, rgb8).preferred == 0);

  // No rounding to whole Hz. Use the EDID preference only when area and refresh tie.
  edid.modes[0] = {k4k60Rb, 0, true, true};
  edid.modes[1] = {k4k60Cta};
  CHECK(buildDpExternalModes(edid, wide, rgb8).preferred == 1);
  edid.modes[1].timing.pixelKhz -= 100;
  CHECK(buildDpExternalModes(edid, wide, rgb8).preferred == 0);
  edid.modes[0] = {k1080p60};
  edid.modes[1] = {k1080p60};
  edid.modes[1].timing.vSyncPositive = false;
  CHECK(buildDpExternalModes(edid, wide, rgb8).preferred == 0);
  edid.modes[1].preferred = true;
  CHECK(buildDpExternalModes(edid, wide, rgb8).preferred == 1);
}

struct HotplugSink : Sink {
  using Sink::Sink;
  std::vector<uint8_t> edid;
  std::vector<Aux> edidReplies;
  size_t nextReply = 0, nextOffset = 0;
  unsigned edidReads = 0, countReads = 0, irqReads = 0, starts = 0, teardowns = 0;
  uint8_t sinkCount = 1, irqVector = 0;
  StatusBytes irqStatus = kEqOk;
  Aux irqReply = Aux::Ack, countReply = Aux::Ack;
  unsigned settleAfter = ~0u;   // pulses' reads until the sink is well again
  bool gone = false;            // the port moved on
  DpExternalTiming runningMode{};
  bool auxOpen = false, phyOn = false, streamOn = false, failStream = false;

  Aux readEdid(size_t offset, uint8_t *bytes, size_t size)
  {
    ++edidReads;
    if (streamOn && !offset) nextOffset = 0;   // read again after a pulse
    CHECK(auxOpen && phyOn == streamOn && offset == nextOffset && size == kDpEdidAuxChunk);
    if (nextReply < edidReplies.size()) {
      const Aux reply = edidReplies[nextReply++];
      if (reply != Aux::Ack) return reply;
    }
    if (offset > edid.size() || size > edid.size() - offset) return Aux::ShortTransfer;
    std::copy_n(edid.data() + offset, size, bytes);
    nextOffset += size;
    return Aux::Ack;
  }

  Aux auxRead(uint32_t addr, uint8_t *bytes, size_t size)
  {
    if (addr == 0) {
      CHECK(!auxOpen && !nextOffset && !streamOn);
      auxOpen = true;
    }
    CHECK(auxOpen);
    if (streamOn && addr == 0x200 && size == 8) {
      ++irqReads;
      if (settleAfter != ~0u && !settleAfter--) irqReply = Aux::Ack, irqStatus = kEqOk, sinkCount = 1;
      if (irqReply == Aux::Ack) {
        bytes[0] = sinkCount;
        bytes[1] = irqVector;
        std::copy(irqStatus.begin(), irqStatus.end(), bytes + 2);
      }
      return irqReply;
    }
    if (!streamOn && addr == 0x200 && size == 1) {
      ++countReads;
      if (countReply == Aux::Ack) bytes[0] = sinkCount;
      return countReply;
    }
    if (addr == 0x202) CHECK(nextOffset == edid.size());
    return Sink::auxRead(addr, bytes, size);
  }

  bool setPhy(uint32_t rate, unsigned lanes, bool enhanced, unsigned swing, unsigned pre)
  {
    phyOn = true;
    return Sink::setPhy(rate, lanes, enhanced, swing, pre);
  }

  bool wanted() { return !gone; }

  bool startStream(DpLink link, const DpExternalTiming &mode)
  {
    CHECK(phyOn && !streamOn && current == Pattern::Disabled && mode.pixelHz);
    CHECK(attempt && attempt <= script.size() && script[attempt - 1].link.rateKhz == link.rateKhz &&
          script[attempt - 1].link.lanes == link.lanes);
    ++starts;
    streamOn = true;
    runningMode = mode;
    return !failStream;
  }

  void teardown()
  {
    CHECK(auxOpen && current == Pattern::Disabled);
    ++teardowns;
    streamOn = phyOn = auxOpen = false;
    runningMode = {};
    nextOffset = 0;
  }
};

using Hotplug = DpHotplugStatus;
constexpr unsigned kLockReads = 1 + kDpRelockMs / kDpSettleStepMs, kGoneReads = 1 + kDpGoneMs / kDpSettleStepMs;

static void checkParked(const DpHotplug &port, const HotplugSink &sink)
{
  CHECK(port.status() != Hotplug::Active);
  CHECK(!port.link().rateKhz && !port.link().lanes && !port.modes().count && !port.modes().timingId(0));
  for (const auto &mode : port.modes().modes) CHECK(mode == DpExternalTiming{});
  CHECK(sink.runningMode == DpExternalTiming{});
  CHECK(!sink.auxOpen && !sink.phyOn && !sink.streamOn && !sink.nextOffset && sink.current == Pattern::Disabled);
}

static void testHotplug()
{
  DpHotplug port;
  const std::vector<StatusBytes> noLock(4, kCrPending);
  HotplugSink sink{{{kDpHbr2Khz, 4}, noLock}, {{kDpHbrKhz, 4}, noLock}, {{kDpRbrKhz, 4}, noLock},
                   {{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 4}}, {{kDpHbr2Khz, 2}}};
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, true, 4) == Hotplug::Disconnected);
  CHECK(port.hpd(sink, true, false, 3) == Hotplug::InvalidPinLanes);
  CHECK(!sink.edidReads && !sink.reads && !sink.writes && !sink.teardowns);

  sink.edid = multiBlockEdid();
  CHECK(port.hpd(sink, true, false, 4) == Hotplug::Active);
  CHECK(sink.attempt == 4 && sink.starts == 1 && sink.streamOn && sink.edidReads == 32);
  CHECK(port.link().rateKhz == kDpHbr2Khz && port.link().lanes == 2);
  CHECK(port.modes().count == 3 && port.modes().modes[0].pixelHz == 241500000);
  CHECK(sink.runningMode == port.modes().modes[0]);
  CHECK(port.hpd(sink, true, false, 4) == Hotplug::Active);
  CHECK(sink.edidReads == 32 && !sink.irqReads && !sink.teardowns);
  sink.irqStatus = {0x77, 0, 1};  // the other two lanes are inactive after fallback
  sink.sinkCount = 0; // direct sinks need not report a count
  sink.irqVector = 4; // CP_IRQ does not trigger training
  CHECK(port.hpd(sink, true, true, 4) == Hotplug::Active);
  CHECK(sink.irqReads == 1 && sink.starts == 1 && !sink.teardowns);
  CHECK(port.sinkStatus()[1] == 4 && port.sinkStatus()[2] == 0x77 && !sink.countReads);

  sink.irqStatus = {0x17, 0, 1};  // second active lane lost equalization
  sink.edid = wireEdid({baseBlock(k1080p60)});
  CHECK(port.hpd(sink, true, true, 4) == Hotplug::Active);
  CHECK(sink.irqReads == 1 + kLockReads && sink.teardowns == 1 && sink.starts == 2 && port.link().lanes == 4);
  CHECK(port.modes().count == 1 && port.modes().modes[0].pixelHz == 148500000 && !port.modes().modes[1].pixelHz);

  sink.edid = wireEdid({baseBlock(k4k30)});
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::Active);
  CHECK(port.link().lanes == 2 && port.modes().count == 1 && port.modes().modes[0].pixelHz == 297000000);
  CHECK(port.hpd(sink, false, true, 2) == Hotplug::Disconnected && sink.teardowns == 3);
  CHECK(!port.sinkStatus()[1] && !port.sinkStatus()[2]);
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected && sink.teardowns == 3);

  for (unsigned cycle = 0; cycle < 6; ++cycle) {
    const DpTiming &mode = cycle & 1 ? k1440p60 : k1080p60;
    sink.edid = wireEdid({baseBlock(mode)});
    sink.script.push_back({{kDpHbr2Khz, 2}});
    CHECK(port.hpd(sink, true, false, 2) == Hotplug::Active);
    CHECK(port.modes().count == 1 && port.modes().modes[0].pixelHz == mode.pixelKhz * 1000);
    CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected);
    checkParked(port, sink);
  }
  CHECK(sink.starts == 9 && sink.teardowns == 9 && sink.attempt == sink.script.size());
}

static void testHotplugErrors()
{
  DpHotplug port;
  for (Aux reply : {Aux::Nack, Aux::ShortTransfer, Aux::IoError, Aux::Defer, Aux::Timeout}) {
    HotplugSink sink({});
    sink.edid = wireEdid({baseBlock(k1080p60)});
    sink.edidReplies = {reply};
    CHECK(port.hpd(sink, true, false, 4) == Hotplug::EdidAuxError);
    CHECK(sink.edidReads == 1 && sink.delays.empty() && sink.reads == 1 && !sink.starts && sink.teardowns == 1);
    checkParked(port, sink);
    CHECK(port.hpd(sink, true, false, 4) == Hotplug::EdidAuxError && sink.edidReads == 1);
    CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected && sink.teardowns == 1);
  }

  HotplugSink sink{{{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}};
  sink.edid = wireEdid({baseBlock(k1080p60)});
  sink.edid[126] = 1; // corrupt the checksum and make the extension count plausible
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::BadEdid && sink.edidReads == 8 && sink.reads == 1);
  checkParked(port, sink);

  sink.edid = wireEdid({baseBlock(k4k60Cta)});
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::NoMode && !sink.starts && sink.attempt == 1);
  checkParked(port, sink);
  sink.edid = wireEdid({baseBlock(k1080p60)});
  sink.failStream = true;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::StreamFailed && sink.starts == 1);
  checkParked(port, sink);
  sink.failStream = false;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active && sink.starts == 2);

  // An unreadable IRQ status invalidates the active stream and tries one fresh training session.
  sink.irqReply = Aux::Timeout;
  sink.faults.push_back({false, 0, Pattern::Disabled, Aux::Nack});
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::TrainFailed && sink.irqReads == kGoneReads && sink.faults[0].used);
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, true, 0) == Hotplug::Disconnected && sink.teardowns == 5);
}

static void testBranchHotplug()
{
  DpHotplug port;
  HotplugSink sink{{{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}, {{kDpHbr2Khz, 2}}};
  sink.caps[5] = 0x15; // TMDS branch, detailed port caps
  sink.caps[7] = 2;
  sink.sinkCount = 0x40; // CP_READY alone means zero sinks
  sink.edid = wireEdid({baseBlock(k1080p60)});
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::NoSink);
  CHECK(sink.countReads == 1 && !sink.edidReads && !sink.starts && sink.teardowns == 1);
  checkParked(port, sink);
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::NoSink && sink.countReads == 1);

  sink.sinkCount = 2; // displays: the branch puts the one stream on both
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.countReads == 2 && sink.starts == 1 && sink.edidReads == 8 && sink.teardowns == 1);

  CHECK(dpSinkCount(0xff, 0x14) == 127 && dpSinkCount(0x40, 0x14) == 0 && dpSinkCount(0xff, 0x11) == 63);
  sink.irqVector = 0x22; // service requests do not change the host SST policy
  sink.irqStatus[2] = 0x81; // LINK_STATUS_UPDATED while the link is healthy
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(port.sinkStatus()[1] == 0x22 && port.sinkStatus()[4] == 0x81);
  CHECK(sink.starts == 1 && sink.teardowns == 1);
  sink.irqStatus[2] = 0; // both lanes still equalized but alignment lost
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.starts == 2 && sink.teardowns == 2 && sink.countReads == 3);

  sink.irqStatus[2] = 0x41; // downstream changed even though count and link are stable: the same display keeps its stream
  const unsigned read = sink.edidReads;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.starts == 2 && sink.teardowns == 2 && sink.edidReads == read + 8);
  sink.edidReplies = {Aux::Defer};   // nor does one that cannot be read just now
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active && sink.starts == 2 && sink.teardowns == 2);
  sink.edidReplies.clear(), sink.nextReply = 0;
  sink.edid = wireEdid({baseBlock(k1440p60)});   // another one does not
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.starts == 3 && sink.teardowns == 3 && sink.countReads == 4);
  CHECK(port.modes().count == 1 && port.modes().modes[0].pixelHz == 241500000);

  // A dock whose output changes mode: no display and no lock for a while, then as before.
  sink.irqStatus = {0, 0, 0x40};
  sink.sinkCount = 0;
  sink.settleAfter = kGoneReads - 1;
  unsigned reads = sink.irqReads;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active && sink.starts == 3 && sink.teardowns == 3 && sink.irqReads == reads + kGoneReads);

  // The port moved on: nobody waits.
  sink.sinkCount = 0;
  sink.gone = true;
  reads = sink.irqReads;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::NoSink && sink.irqReads == reads + 1);
  sink.gone = false;
  sink.sinkCount = 1;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active && sink.starts == 4 && sink.teardowns == 5);

  sink.sinkCount = 0;
  reads = sink.irqReads;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::NoSink);
  CHECK(sink.starts == 4 && sink.irqReads == reads + kGoneReads);
  checkParked(port, sink);
  CHECK(port.hpd(sink, false, false, 0) == Hotplug::Disconnected);

  sink.countReply = Aux::ShortTransfer;
  CHECK(port.hpd(sink, true, false, 2) == Hotplug::TrainFailed);
  const unsigned torn = sink.teardowns;
  checkParked(port, sink);
  sink.countReply = Aux::Ack;
  sink.sinkCount = 1;
  CHECK(port.hpd(sink, true, true, 2) == Hotplug::Active);
  CHECK(sink.starts == 5);
  CHECK(port.hpd(sink, false, true, 0) == Hotplug::Disconnected && sink.teardowns == torn + 1);
  checkParked(port, sink);
}

static void testQmpTables()
{
  static_assert(sm8750_dp_qmp_sm8750_max_mbps * 100 == kDpHbr3Khz);
  const struct {
    uint32_t rateKhz;
    const Sm8750DpQmpWrite *overlay;
    const uint8_t (&swing)[4][4], (&pre)[4][4];
  } supported[] = {
    {kDpRbrKhz, sm8750_dp_qmp_serdes_rbr, sm8750_dp_qmp_swing_hbr_rbr, sm8750_dp_qmp_pre_emphasis_hbr_rbr},
    {kDpHbrKhz, sm8750_dp_qmp_serdes_hbr, sm8750_dp_qmp_swing_hbr_rbr, sm8750_dp_qmp_pre_emphasis_hbr_rbr},
    {kDpHbr2Khz, sm8750_dp_qmp_serdes_hbr2, sm8750_dp_qmp_swing_hbr3_hbr2, sm8750_dp_qmp_pre_emphasis_hbr3_hbr2},
    {kDpHbr3Khz, sm8750_dp_qmp_serdes_hbr3, sm8750_dp_qmp_swing_hbr3_hbr2, sm8750_dp_qmp_pre_emphasis_hbr3_hbr2},
  };
  DpQmpPhySettings settings;
  for (const auto &rate : supported) {
    for (unsigned swing = 0; swing <= 4; ++swing) {
      for (unsigned pre = 0; pre <= 4; ++pre) {
        CHECK(lookupDpQmpPhy(rate.rateKhz, {0, 0}, settings));
        const bool found = lookupDpQmpPhy(rate.rateKhz, {swing, pre}, settings);
        CHECK(found == (swing + pre <= 3));
        if (found && swing + pre <= 3) {
          CHECK(settings.rate && settings.rate->link_clk_hz == rate.rateKhz * 1000u &&
                settings.rate->link_mbps == rate.rateKhz / 100 && settings.rate->serdes == rate.overlay &&
                settings.rate->serdes_count == 9);
          CHECK(settings.swing == rate.swing[swing][pre] && settings.preemphasis == rate.pre[swing][pre]);
        } else {
          CHECK(!settings.rate && !settings.swing && !settings.preemphasis);
        }
        const DpDrive drive = clampDpDrive(swing, pre);
        CHECK(drive.swing == std::min(swing, 3u) && drive.preemphasis == std::min(pre, 3 - drive.swing));
        CHECK(lookupDpQmpPhy(rate.rateKhz, drive, settings));
      }
    }
  }
  for (uint32_t rate : {0u, kDpRbrKhz - 1, kDpHbr2Khz + 1, kDpHbr3Khz + 1, UINT32_MAX}) {
    CHECK(lookupDpQmpPhy(kDpHbr2Khz, {1, 0}, settings));
    CHECK(!lookupDpQmpPhy(rate, {0, 0}, settings));
    CHECK(!settings.rate && !settings.swing && !settings.preemphasis);
  }
  CHECK(!lookupDpQmpPhy(kDpHbrKhz, {0, UINT32_MAX}, settings));
  CHECK(!lookupDpQmpPhy(kDpHbrKhz, {UINT32_MAX, 0}, settings));
  CHECK((clampDpDrive(UINT32_MAX, UINT32_MAX) == DpDrive{3, 0}));
}

int main()
{
  testEdidTimings();
  testMalformedEdid();
  testHdmiVsdb();
  testDisplayId();
  testModeBudget();
  testTrainSuccess();
  testTrainFallback();
  testTrainErrors();
  testReceiverCaps();
  testStreamMath();
  testBandwidthMatrix();
  testExternalModes();
  testHotplug();
  testHotplugErrors();
  testBranchHotplug();
  testQmpTables();
  std::printf("Sm8750Dp models: %s\n", failures ? "failed" : "passed");
  return failures != 0;
}
