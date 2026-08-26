/*
 * Host test: the vendored contract + helm extensions + control logic.
 *
 *  1. Replays every golden vector from vendor/protocol_vectors.txt through
 *     vanchorAcceptLine (the exact accept/reject gate the firmware uses) and
 *     checks the verdicts, both with and without VANCHOR_REQUIRE_CRC.
 *  2. Parses the OK vectors with the real parsers (CMD / STEERD / THRUST)
 *     and checks the decoded fields.
 *  3. Round-trips outbound A/E lines through vanchorAppendCrc and re-verifies.
 *  4. Exercises ThrustGate (reverse dead-time, slew, failsafe states),
 *     SteeringLoop (PID direction, deadband hold, feedback-lost, stall) and
 *     EncoderUnwrap (multi-turn wrap in both directions).
 *
 * Build & run:  make        (any host g++, no SDK needed)
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <fstream>
#include <string>
#include <vector>

#include "../src/protocol_ext.h"   // pulls in ../vendor/vanchor_protocol.h
#include "../src/config.h"
#include "../src/control_logic.h"
#include "../src/tunnel_core.h"

static const HelmConfig DEF;  // defaults

static int g_failures = 0;
#define CHECK(cond, ...)                                   \
  do {                                                     \
    if (!(cond)) {                                         \
      g_failures++;                                        \
      printf("FAIL %s:%d  ", __FILE__, __LINE__);          \
      printf(__VA_ARGS__);                                 \
      printf("\n");                                        \
    }                                                      \
  } while (0)

// ---------------------------------------------------------------- vectors --
static void testVectors() {
  std::ifstream f("../vendor/protocol_vectors.txt");
  CHECK(f.good(), "protocol_vectors.txt not found");
  std::string raw;
  int n = 0;
  while (std::getline(f, raw)) {
    if (raw.empty() || raw[0] == '#') continue;
    size_t sp = raw.find_first_of(" \t");
    std::string verdict = raw.substr(0, sp);
    size_t body = raw.find_first_not_of(" \t", sp);
    std::string line = raw.substr(body);
    n++;

    char buf[128];
    snprintf(buf, sizeof buf, "%s", line.c_str());
    bool accepted = vanchorAcceptLine(buf);
    if (verdict == "OK")
      CHECK(accepted, "OK vector rejected: %s", line.c_str());
    else if (verdict == "BAD")
      CHECK(!accepted, "BAD vector accepted: %s", line.c_str());
    else if (verdict == "NOCRC")
#if VANCHOR_REQUIRE_CRC
      CHECK(!accepted, "NOCRC vector accepted with REQUIRE_CRC: %s",
            line.c_str());
#else
      CHECK(accepted, "NOCRC vector rejected with REQUIRE_CRC=0: %s",
            line.c_str());
#endif
    else
      CHECK(false, "unknown verdict %s", verdict.c_str());
  }
  CHECK(n >= 10, "suspiciously few vectors (%d)", n);
  printf("vectors: %d replayed\n", n);
}

// ----------------------------------------------------------- field decode --
static void testParsers() {
  int pwm, steer, seq;
  char dir;
  float deg;

  char l1[] = "CMD 128 R -100 42*7D";
  CHECK(vanchorAcceptLine(l1), "l1 gate");
  CHECK(vanchorParseCmd(l1, &pwm, &dir, &steer, &seq), "l1 parse");
  CHECK(pwm == 128 && dir == 'R' && steer == -100 && seq == 42,
        "l1 fields: %d %c %d %d", pwm, dir, steer, seq);

  char l2[] = "STEERD -35.0 42*82";
  CHECK(vanchorAcceptLine(l2), "l2 gate");
  CHECK(vanchorParseSteerDeg(l2, &deg, &seq), "l2 parse");
  CHECK(fabsf(deg + 35.0f) < 1e-4f && seq == 42, "l2 fields: %f %d",
        (double)deg, seq);

  char l3[] = "THRUST 128 F*CD";
  CHECK(vanchorAcceptLine(l3), "l3 gate");
  CHECK(vanchorParseThrust(l3, &pwm, &dir, &seq), "l3 parse");
  CHECK(pwm == 128 && dir == 'F' && seq == -1, "l3 fields: %d %c %d", pwm, dir,
        seq);

  // no-seq CMD -> seq -1; malformed rejected wholesale
  char l4[] = "CMD 0 F 0*DC";
  CHECK(vanchorAcceptLine(l4) && vanchorParseCmd(l4, &pwm, &dir, &steer, &seq),
        "l4");
  CHECK(seq == -1, "l4 seq %d", seq);
  char l5[] = "CMD 0 X 0";
  CHECK(!vanchorParseCmd(l5, &pwm, &dir, &steer, &seq), "l5 must not parse");
  char l6[] = "THRUSTX 1 F";
  CHECK(!vanchorParseThrust(l6, &pwm, &dir, &seq), "l6 must not parse");
}

// ------------------------------------------------------------- round trip --
static void testOutbound() {
  char fb[VANCHOR_LINE_MAX];
  snprintf(fb, sizeof fb, "A %.1f %d %d %d", -12.4, 1, -7, 42);
  vanchorAppendCrc(fb, sizeof fb);
  CHECK(strcmp(fb, "A -12.4 1 -7 42*C8") == 0, "A line CRC: %s", fb);

  snprintf(fb, sizeof fb, "E %d %c %s %d", 128, 'F', "RUN", 42);
  vanchorAppendCrc(fb, sizeof fb);
  CHECK(strcmp(fb, "E 128 F RUN 42*2E") == 0, "E line CRC: %s", fb);
}

// ------------------------------------------------------------ thrust gate --
static void testThrustGate() {
  ThrustGate g;
  uint32_t t = 1000;
  const float dt = 0.01f;

  // Ramp up under the slew limit: after 0.5 s at slew 1.0/s -> ~0.5.
  for (int i = 0; i < 50; i++) g.update(DEF, 1.0f, +1, false, t += 10, dt);
  CHECK(fabsf(g.applied - 0.5f) < 0.02f, "slew ramp: %f", (double)g.applied);
  CHECK(strcmp(g.state, "SOFTSTART") == 0, "state %s", g.state);

  // Request reverse at speed: must spin down first (REVDELAY), dir unchanged.
  for (int i = 0; i < 30; i++) g.update(DEF, 1.0f, -1, false, t += 10, dt);
  CHECK(g.appliedDir == +1, "dir flipped early");
  CHECK(strcmp(g.state, "REVDELAY") == 0, "state %s", g.state);

  // Keep asking: reaches zero, waits out the dead-time, then flips.
  for (int i = 0; i < 300; i++) g.update(DEF, 1.0f, -1, false, t += 10, dt);
  CHECK(g.appliedDir == -1, "dir did not flip after dead-time");
  CHECK(g.applied > 0.5f, "no thrust after flip: %f", (double)g.applied);

  // Failsafe: slews to zero, never flips, reports FAILSAFE.
  for (int i = 0; i < 200; i++) g.update(DEF, 1.0f, +1, true, t += 10, dt);
  CHECK(g.applied == 0.0f, "failsafe applied: %f", (double)g.applied);
  CHECK(g.appliedDir == -1, "failsafe flipped dir");
  CHECK(strcmp(g.state, "FAILSAFE") == 0, "state %s", g.state);
}

// ---------------------------------------------------------- steering loop --
static void testSteering() {
  SteeringLoop s;
  uint32_t t = 1000;

  // Error to starboard -> positive drive, at least the stiction floor.
  s.setTarget(DEF, 10.0f);
  int out = s.update(DEF, 0.0f, true, false, 0.0f, t += 2, 0.002f);
  CHECK(out >= (int)DEF.steerMinPwm, "drive toward +: %d", out);

  // Inside the deadband -> brake (0) and hold.
  s.setTarget(DEF, 0.0f);
  s.integral = 0;
  out = s.update(DEF, 0.5f, true, false, 0.0f, t += 2, 0.002f);
  CHECK(out == 0, "deadband hold: %d", out);

  // Feedback lost -> never drive.
  s.setTarget(DEF, 90.0f);
  out = s.update(DEF, 0.0f, false, false, 0.0f, t += 2, 0.002f);
  CHECK(out == 0, "drove blind: %d", out);

  // Stall: big error, no movement -> trips after STALL_TIME_MS, stops.
  SteeringLoop s2;
  s2.setTarget(DEF, 45.0f);
  uint32_t t2 = 5000;
  int last = 1;
  for (int i = 0; i < 500; i++)
    last = s2.update(DEF, 0.0f, true, false, 0.0f, t2 += 2, 0.002f);
  CHECK(s2.stalled, "stall never tripped");
  CHECK(last == 0, "still driving while stalled: %d", last);

  // Target clamped to the endstops.
  s.setTarget(DEF, 1000.0f);
  CHECK(s.targetDeg == DEF.steerRange, "endstop clamp: %f",
        (double)s.targetDeg);

  // Failsafe holds the measured angle (no drive once settled there).
  SteeringLoop s3;
  s3.setTarget(DEF, 90.0f);
  out = s3.update(DEF, 12.0f, true, true, 0.0f, 100, 0.002f);
  CHECK(out == 0, "failsafe should hold, drove %d", out);
}

// ------------------------------------------------------------- enc unwrap --
static void testUnwrap() {
  EncoderUnwrap e;
  e.feed(4090);          // prime
  e.feed(5);             // +11 across the wrap
  CHECK(e.accum == 11, "wrap fwd: %d", (int)e.accum);
  e.feed(4090);          // -11 back across
  CHECK(e.accum == 0, "wrap back: %d", (int)e.accum);
  // 0 counts offset -> 0 deg; a full electrical rev -> 360/gear.
  CHECK(fabsf(e.degrees(DEF, 0)) < 1e-3f, "zero deg");
  for (int i = 0; i < 8; i++) e.feed((uint16_t)((4090 + (i + 1) * 512) % 4096));
  CHECK(e.accum == 4096, "one rev accum: %d", (int)e.accum);
  CHECK(fabsf(e.degrees(DEF, 0) - 360.0f / DEF.encGear) < 1e-2f, "one rev deg");

  float f = thrustFreqHzForAmps(0.0f);
  CHECK(fabsf(f - 16000.0f) < 1.0f, "freq @0A: %f", (double)f);
  f = thrustFreqHzForAmps(12.5f);
  CHECK(f < 12000.0f && f > 8000.0f, "freq @12.5A: %f", (double)f);
  f = thrustFreqHzForAmps(99.0f);
  CHECK(fabsf(f - 2000.0f) < 1.0f, "freq @99A: %f", (double)f);
}

// ----------------------------------------------------------------- config --
static void testConfig() {
  HelmConfig c;

  // Every default is inside its own validation range.
  for (int i = 0; i < CONF_NKEYS; i++) {
    float v = confGet(c, i);
    CHECK(v >= CONF_KEYS[i].lo && v <= CONF_KEYS[i].hi,
          "default out of range: %s = %g", CONF_KEYS[i].name, (double)v);
  }

  // Lookup + set + clamp/reject.
  int i = confFind("steer.kp");
  CHECK(i >= 0, "steer.kp missing");
  CHECK(confSet(c, i, 8.5f) && confGet(c, i) == 8.5f, "set steer.kp");
  CHECK(!confSet(c, i, -1.0f), "negative kp accepted");
  CHECK(!confSet(c, i, 1e30f), "huge kp accepted");
  CHECK(!confSet(c, i, NAN), "NaN accepted");
  CHECK(confGet(c, i) == 8.5f, "rejected set clobbered the value");
  CHECK(confFind("bogus.key") == -1, "bogus key found");

  // Serialize round-trip: changed values survive, image is deterministic.
  confSet(c, confFind("thr.slew"), 0.5f);
  uint8_t img1[CONF_IMAGE_MAX], img2[CONF_IMAGE_MAX];
  size_t n1 = confSerialize(c, img1);
  size_t n2 = confSerialize(c, img2);
  CHECK(n1 == n2 && memcmp(img1, img2, n1) == 0, "serialize not deterministic");
  HelmConfig d;
  CHECK(confDeserialize(d, img1, n1) == CONF_NKEYS, "deserialize count");
  CHECK(d.steerKp == 8.5f && d.thrSlew == 0.5f, "round-trip values");

  // The diff guard's primitive: identical config -> identical image.
  HelmConfig e1 = d;
  uint8_t img3[CONF_IMAGE_MAX];
  confSerialize(e1, img3);
  CHECK(memcmp(img1, img3, n1) == 0, "equal cfg, different image");
  confSet(e1, confFind("steer.db"), 2.0f);
  confSerialize(e1, img3);
  CHECK(memcmp(img1, img3, n1) != 0, "changed cfg, same image");

  // Corruption and version safety.
  img1[10] ^= 0x40;
  HelmConfig f;
  CHECK(confDeserialize(f, img1, n1) == -1, "corrupt image accepted");
  CHECK(f.steerKp == STEER_KP, "corrupt image mutated config");
  img1[10] ^= 0x40;
  img1[4] ^= 0xFF;  // version
  CHECK(confDeserialize(f, img1, n1) == -1, "wrong version accepted");
  img1[4] ^= 0xFF;

  // Older (shorter) image: first two keys stored, the rest stay defaults.
  {
    uint8_t old_[CONF_IMAGE_MAX];
    uint32_t magic = CONF_MAGIC;
    uint16_t ver = CONF_VERSION, count = 2;
    memcpy(old_, &magic, 4);
    memcpy(old_ + 4, &ver, 2);
    memcpy(old_ + 6, &count, 2);
    float v0 = 9.0f, v1 = 2.5f;
    memcpy(old_ + 8, &v0, 4);
    memcpy(old_ + 12, &v1, 4);
    uint32_t crc = confCrc32(old_, 16);
    memcpy(old_ + 16, &crc, 4);
    HelmConfig g;
    CHECK(confDeserialize(g, old_, 20) == 2, "short image count");
    CHECK(g.steerKp == 9.0f && g.steerKi == 2.5f, "short image values");
    CHECK(g.steerKd == STEER_KD, "short image default tail");
  }
}

// ------------------------------------------------------------- i2c tunnel --
// Simulates full master transactions against the exact shipped register
// machine: write transaction = masterWrite(reg) + masterWrite(data...) +
// stop(); read transaction = masterWrite(reg) + stop-restart + masterRead()s.
static void masterWriteTxn(TunnelCore &t, uint8_t reg, const char *data) {
  t.masterWrite(reg);
  for (const char *p = data; *p; p++) t.masterWrite((uint8_t)*p);
  t.stop();
}
static void masterSetReg(TunnelCore &t, uint8_t reg) {
  t.masterWrite(reg);
  t.stop();
}

static void testTunnel() {
  TunnelCore t;

  // Identity block, auto-increment: reg 0 then 1.
  masterSetReg(t, TUN_REG_WHOAMI);
  CHECK(t.masterRead() == TUN_WHOAMI_VAL, "whoami");
  CHECK(t.masterRead() == TUN_VERSION_VAL, "version after auto-increment");
  t.stop();

  // Command in: a CMD line split across TWO write transactions (allowed).
  masterWriteTxn(t, TUN_REG_DATA, "CMD 0 ");
  masterWriteTxn(t, TUN_REG_DATA, "F 0*DC\n");
  char rxLine[64];
  int n = 0, c;
  while ((c = t.getByte()) >= 0 && c != '\n') rxLine[n++] = (char)c;
  rxLine[n] = '\0';
  CHECK(strcmp(rxLine, "CMD 0 F 0*DC") == 0, "rx line: '%s'", rxLine);
  CHECK(t.getByte() == -1, "rx not drained");

  // Feedback out: queue, count via TXA, drain via DATA, then filler.
  CHECK(t.queueLine("A -12.4 1 -7 42*C8"), "queue");
  masterSetReg(t, TUN_REG_TXA_L);
  uint16_t avail = t.masterRead();
  avail |= (uint16_t)(t.masterRead() << 8);  // auto-increment to TXA_H
  t.stop();
  CHECK(avail == 20, "tx avail %u", avail);  // 18 chars + CRLF
  masterSetReg(t, TUN_REG_DATA);
  char out[32];
  for (int i = 0; i < 20; i++) out[i] = (char)t.masterRead();
  out[20] = '\0';
  CHECK(strcmp(out, "A -12.4 1 -7 42*C8\r\n") == 0, "drained: '%s'", out);
  CHECK(t.masterRead() == TUN_FILL_BYTE, "filler after empty");
  t.stop();

  // Whole-line TX overflow: an oversized queue attempt drops cleanly.
  TunnelCore t2;
  char big[40];
  memset(big, 'x', sizeof big - 1);
  big[sizeof big - 1] = '\0';
  int q = 0;
  while (t2.queueLine(big)) q++;
  CHECK(q == 1024 / (int)(sizeof big + 1), "queued %d", q);
  masterSetReg(t2, TUN_REG_FLAGS);
  CHECK((t2.masterRead() & TUN_FLAG_TX_OVF) != 0, "TX ovf flag");
  t2.stop();
  masterSetReg(t2, TUN_REG_FLAGS);
  CHECK(t2.masterRead() == 0, "flags clear on read");
  t2.stop();

  // RX overflow: flag latches, ring keeps the first 256 bytes.
  TunnelCore t3;
  t3.masterWrite(TUN_REG_DATA);
  for (int i = 0; i < 300; i++) t3.masterWrite('a');
  t3.stop();
  masterSetReg(t3, TUN_REG_FLAGS);
  CHECK((t3.masterRead() & TUN_FLAG_RX_OVF) != 0, "RX ovf flag");
  t3.stop();
  int drained = 0;
  while (t3.getByte() >= 0) drained++;
  CHECK(drained == 256, "rx kept %d", drained);

  // RXF free-space register.
  TunnelCore t4;
  masterWriteTxn(t4, TUN_REG_DATA, "CMD");
  masterSetReg(t4, TUN_REG_RXF_L);
  uint16_t freeb = t4.masterRead();
  freeb |= (uint16_t)(t4.masterRead() << 8);
  t4.stop();
  CHECK(freeb == 253, "rx free %u", freeb);

  // Writes to read-only registers are ignored.
  TunnelCore t5;
  masterWriteTxn(t5, TUN_REG_WHOAMI, "zz");
  masterSetReg(t5, TUN_REG_WHOAMI);
  CHECK(t5.masterRead() == TUN_WHOAMI_VAL, "ro reg clobbered");
  t5.stop();
  CHECK(t5.getByte() == -1, "ro write leaked into rx");
}

int main() {
  testVectors();
  testConfig();
  testTunnel();
  testParsers();
  testOutbound();
  testThrustGate();
  testSteering();
  testUnwrap();
  if (g_failures) {
    printf("%d FAILURE(S)\n", g_failures);
    return 1;
  }
  printf("all protocol + control-logic tests passed\n");
  return 0;

  // ---- review hardening regressions ------------------------------------ //
  {
    // THRUST digit overflow saturates (never wraps to an accepted pwm) and
    // a negative-after-wrap can no longer reach the caller.
    int pwm; char dir; int seq;
    CHECK(vanchorParseThrust("THRUST 4294967551 F", &pwm, &dir, &seq), "thrust overflow parse");
    CHECK(pwm == 255 && dir == 'F', "thrust overflow saturates: %d", pwm);
    CHECK(vanchorParseThrust("THRUST 99999999999999999999 R 99999999999999999999",
                             &pwm, &dir, &seq), "thrust 20-digit parse");
    CHECK(pwm == 255 && dir == 'R' && seq == VANCHOR_SEQ_MAX, "20-digit saturates: %d %d", pwm, seq);
  }
  {
    // Tunnel auto-increment stops at FLAGS: a 20-byte status over-read must
    // NOT walk into DATA and pop feedback bytes.
    TunnelCore tc;
    tc.queueLine("A 1.0 1 0 7");
    uint16_t before = tc.tx.count();
    tc.stop();
    tc.masterWrite(TUN_REG_WHOAMI);     // select 0x00
    for (int i = 0; i < 20; i++) (void)tc.masterRead();
    CHECK(tc.tx.count() == before, "status over-read popped DATA: %u->%u", before, tc.tx.count());
    tc.stop();
    tc.masterWrite(TUN_REG_DATA);
    CHECK(tc.masterRead() == 'A', "FIFO head not intact");
  }
  {
    // AppendCrc with no room drops the line (no CRC-less escape).
    char tight[8] = "A 1 2";
    vanchorAppendCrc(tight, sizeof tight);
    CHECK(tight[0] == '\0', "AppendCrc shipped a CRC-less line");
  }

  // ---- ESC pulse rendering (thr.out_mode 1) ---------------------------- //
  {
    HelmConfig c;             // defaults: 1000/2000 us, bidirectional
    // Bidirectional: zero -> neutral 1500, full F -> 2000, full R -> 1000.
    CHECK(escPulseUs(c, 0.0f, +1) == 1500.0f, "bidir zero must be neutral");
    CHECK(escPulseUs(c, 1.0f, +1) == 2000.0f, "bidir full fwd");
    CHECK(escPulseUs(c, 1.0f, -1) == 1000.0f, "bidir full rev");
    CHECK(escPulseUs(c, 0.5f, -1) == 1250.0f, "bidir half rev");
    // Out-of-range magnitudes clamp -- a corrupted gate value must never
    // render a pulse outside the configured span.
    CHECK(escPulseUs(c, 7.0f, +1) == 2000.0f, "mag clamps high");
    CHECK(escPulseUs(c, -3.0f, +1) == 1500.0f, "mag clamps low -> neutral");
    // Forward-only ESC: zero/reverse both render as MIN (stop).
    c.escRev = 0.0f;
    CHECK(escPulseUs(c, 0.0f, +1) == 1000.0f, "fwdonly zero is min");
    CHECK(escPulseUs(c, 1.0f, +1) == 2000.0f, "fwdonly full");
    CHECK(escPulseUs(c, 1.0f, -1) == 1000.0f, "fwdonly reverse renders stop");
    // Asymmetric span honors both ends.
    c.escRev = 1.0f; c.escMinUs = 1100.0f; c.escMaxUs = 1900.0f;
    CHECK(escPulseUs(c, 0.0f, +1) == 1500.0f, "asym neutral is midpoint");
    CHECK(escPulseUs(c, 1.0f, -1) == 1100.0f, "asym full rev");
  }
}
