/* Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
 * Licence: GPL-2.0-or-later (it is built into RetroArch for Game Vault and our xemu, both GPL).
 * The master copy is remote-stream/host/ in the Game Vault source; this one is copied in for the build.
 *
 * Game Vault remote play, the emulator's side: see gvrp_host.h and remote-stream/PROTOCOL.md.
 * Threads: "net" accepts the phone and reads its messages; "send" writes the queued messages; "enc" runs the
 * hardware encoder's events (it asks for a frame, it hands back video). The drawing thread only copies its picture
 * into our texture, converts it to NV12 on the GPU and hands it to the encoder when the encoder has asked for one.
 * Measured on the Series X (RemoteProbe, 2026-10-23): 720p60 and 1080p60, ~10 ms from frame in to video out,
 * 0.3 ms GPU for the conversion, well under 1 ms of processor time per frame.
 */
#include "gvrp_host.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <codecapi.h>
#include <icodecapi.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

const UINT kW = 1280, kH = 720;                // the stream's size (protocol 1: 720p, 10 Mbit/s)
const UINT kBitrate = 10000000;
const size_t kMaxQueued = 2 << 20;             // more than this waiting to be sent: drop, start again on a key frame

std::atomic<void (*)(const char *)> g_log{nullptr};

void Log(const std::string &s) {
   // called from the library's threads: nothing may escape from here (an exception ends the whole app)
   // No OutputDebugString: it works by raising an exception, and on the console a network thread ended RetroArch
   // inside it at the phone's quit (crash dumps of 1.22.2.67-.69)
   try {
      auto log = g_log.load();
      if (log) log(("remote play: " + s).c_str());
   } catch (...) {
   }
}

std::string Fmt(const char *f, ...) {
   char b[512];
   va_list a;
   va_start(a, f);
   vsnprintf(b, sizeof b, f, a);
   va_end(a);
   return b;
}

uint64_t NowUs() {
   static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
   LARGE_INTEGER c;
   QueryPerformanceCounter(&c);
   return uint64_t(double(c.QuadPart) * 1e6 / double(f.QuadPart));
}

template <class T> void Rel(T *&p) {
   if (p) p->Release();
   p = nullptr;
}

std::string Msg(uint8_t type, const void *body, size_t len) {
   std::string m(5 + len, '\0');
   m[0] = char(type);
   uint32_t l = uint32_t(len);
   memcpy(&m[1], &l, 4);
   if (len) memcpy(&m[5], body, len);
   return m;
}

// The Xbox's encoder (tested 2026-10-24) writes its SPS without VUI and with picture order type 0: a decoder then
// has to assume frames may come out of order and holds up to a whole DPB of them before showing one (the Android
// emulator's decoder showed none at all). As Moonlight does, the SPS gets a VUI saying "never reordered, one frame
// buffered" (bitstream_restriction). Only a Baseline/Main/Extended SPS without VUI is changed; anything else is
// sent as it came.
struct BitReader {
   std::vector<uint8_t> b;   // without emulation prevention bytes
   size_t p = 0;
   bool bad = false;
   BitReader(const uint8_t *d, size_t n) {
      int zeros = 0;
      for (size_t i = 0; i < n; i++) {
         if (zeros >= 2 && d[i] == 3) {
            zeros = 0;
            continue;
         }
         b.push_back(d[i]);
         zeros = d[i] ? 0 : zeros + 1;
      }
   }
   uint32_t u(int n) {
      uint32_t v = 0;
      for (int i = 0; i < n; i++) {
         if (p >= b.size() * 8) {
            bad = true;
            return 0;
         }
         v = v << 1 | ((b[p >> 3] >> (7 - (p & 7))) & 1);
         p++;
      }
      return v;
   }
   uint32_t ue() {
      int z = 0;
      while (!u(1) && !bad && z < 32) z++;
      return z ? ((1u << z) - 1 + u(z)) : 0;
   }
};
struct BitWriter {
   std::vector<uint8_t> bits;
   void u(int n, uint32_t v) {
      for (int i = n - 1; i >= 0; i--) bits.push_back(uint8_t((v >> i) & 1));
   }
   void ue(uint32_t v) {
      v++;
      int n = 0;
      for (uint32_t t = v; t; t >>= 1) n++;
      u(n - 1, 0);
      u(n, v);
   }
   std::string Rbsp() {   // trailing bits, then emulation prevention
      bits.push_back(1);
      while (bits.size() % 8) bits.push_back(0);
      std::string out;
      int zeros = 0;
      for (size_t i = 0; i < bits.size(); i += 8) {
         uint8_t x = 0;
         for (int k = 0; k < 8; k++) x = uint8_t(x << 1 | bits[i + k]);
         if (zeros >= 2 && x <= 3) {
            out += char(3);
            zeros = 0;
         }
         out += char(x);
         zeros = x ? 0 : zeros + 1;
      }
      return out;
   }
};
// sps: one SPS NAL unit (its header byte first, no start code). "" when it is left as it is.
std::string SpsWithVui(const uint8_t *sps, size_t n) {
   if (n < 4) return "";
   BitReader r(sps + 1, n - 1);
   BitWriter w;
   uint32_t prof = r.u(8);
   if (prof != 66 && prof != 77 && prof != 88) return "";   // High and others carry more fields first
   w.u(8, prof);
   w.u(8, r.u(8));
   w.u(8, r.u(8));
   w.ue(r.ue());   // sps id
   w.ue(r.ue());   // log2 max frame num - 4
   uint32_t poc = r.ue();
   if (poc > 2 || poc == 1) return "";   // type 1 has a list of offsets: not seen, not handled
   w.ue(poc);
   if (poc == 0) w.ue(r.ue());
   uint32_t refs = r.ue();
   w.ue(refs);
   w.u(1, r.u(1));   // gaps in frame num allowed
   w.ue(r.ue());     // width in macroblocks - 1
   w.ue(r.ue());     // height in map units - 1
   uint32_t frameOnly = r.u(1);
   w.u(1, frameOnly);
   if (!frameOnly) w.u(1, r.u(1));
   w.u(1, r.u(1));   // direct 8x8 inference
   uint32_t crop = r.u(1);
   w.u(1, crop);
   if (crop)
      for (int i = 0; i < 4; i++) w.ue(r.ue());
   if (r.u(1) || r.bad) return "";   // has a VUI already (or could not be read): left alone
   w.u(1, 1);                         // vui_parameters_present
   for (int i = 0; i < 8; i++) w.u(1, 0);   // aspect, overscan, signal type, chroma loc, timing, 2x hrd, pic struct
   w.u(1, 1);                         // bitstream_restriction
   w.u(1, 1);                         // motion vectors over picture boundaries
   w.ue(0);                           // max bytes per picture: no limit
   w.ue(0);                           // max bits per macroblock: no limit
   w.ue(16);                          // log2 max motion vector length, horizontal
   w.ue(16);                          // and vertical
   w.ue(0);                           // max_num_reorder_frames
   w.ue(refs ? refs : 1);             // max_dec_frame_buffering
   return std::string(1, char(sps[0])) + w.Rbsp();
}
// one access unit (Annex B): the same, with its SPS given the VUI
std::string FixAccessUnit(const uint8_t *p, size_t len) {
   std::string out;
   auto next = [&](size_t from) {
      for (size_t k = from; k + 3 <= len; k++)
         if (!p[k] && !p[k + 1] && p[k + 2] == 1) return k;
      return len;
   };
   size_t sc = next(0);
   out.append((const char *)p, sc);
   while (sc < len) {
      size_t start = sc + 3, end = next(start);
      size_t nalEnd = end;
      while (nalEnd > start && !p[nalEnd - 1] && end < len) nalEnd--;   // the next start code's leading zero
      std::string fixed;
      if (nalEnd > start && (p[start] & 31) == 7) fixed = SpsWithVui(p + start, nalEnd - start);
      out.append((const char *)p + sc, 3);
      if (!fixed.empty()) out += fixed;
      else out.append((const char *)p + start, nalEnd - start);
      out.append((const char *)p + nalEnd, end - nalEnd);
      sc = end;
   }
   return out;
}

struct Host {
   // ---- network ----
   int port = 0;
   std::string token;
   SOCKET listener = INVALID_SOCKET;
   SOCKET phone = INVALID_SOCKET;   // guarded by sockLock
   std::atomic<bool> running{false};
   // Sockets: the console checks handles strictly, and a socket used or closed after another thread closed it
   // ends the app (STATUS_INVALID_HANDLE: the phone's quit, crash dumps of 1.22.2.67-.71). So only the network
   // thread closes its sockets (the listener when it ends), and never one another thread may be using: sockLock
   // guards phone and pending, and the sender says which socket it is sending on.
   std::mutex sockLock;
   SOCKET pending = INVALID_SOCKET;                // a connection still in its hello
   std::atomic<SOCKET> sendingOn{INVALID_SOCKET};  // the sender is inside send() on this one
   void Drop(SOCKET &slot, SOCKET c) {             // network thread: c is no longer shared, then closed
      {
         std::lock_guard<std::mutex> l(sockLock);
         slot = INVALID_SOCKET;
      }
      shutdown(c, SD_BOTH);                        // a send blocked on it returns
      while (sendingOn == c) Sleep(1);
      closesocket(c);
   }
   std::atomic<bool> netDone{false}, senderDone{false}, encDone{false};   // each thread says when it has ended
   std::thread net, sender, enc;
   std::mutex qlock;
   std::condition_variable qwake;
   std::deque<std::string> queue;
   size_t queued = 0;
   std::atomic<bool> wantKey{false};
   std::atomic<bool> quit{false};
   std::atomic<uint64_t> lostAt{0};    // when the phone went without saying quit (0: none gone)
   std::atomic<bool> connected{false};
   std::atomic<bool> needConfig{false};

   // ---- the phone's controller ----
   std::mutex padLock;
   gvrp_pad_state pad{};
   uint16_t padLatched = 0;   // buttons pressed since the game last read the pad: a tap shorter than a frame still counts
   uint64_t padAt = 0;

   // ---- GPU and encoder (made on the first frame after a phone came) ----
   std::mutex gpuLock;
   ID3D11Device *dev = nullptr;
   ID3D11DeviceContext *ctx = nullptr;
   ID3D11VideoDevice *vdev = nullptr;
   ID3D11VideoContext *vctx = nullptr;
   ID3D11VideoProcessorEnumerator *vpe = nullptr;
   ID3D11VideoProcessor *vp = nullptr;
   ID3D11Texture2D *copy = nullptr;            // the game's picture, copied (the back buffer cannot be read as is)
   ID3D11VideoProcessorInputView *copyView = nullptr;
   UINT copyW = 0, copyH = 0;
   DXGI_FORMAT copyFmt = DXGI_FORMAT_UNKNOWN;
   static const int kRing = 3;
   ID3D11Texture2D *nv12[kRing] = {};
   ID3D11VideoProcessorOutputView *nv12View[kRing] = {};
   int ringNext = 0;
   IMFDXGIDeviceManager *mgr = nullptr;
   UINT mgrToken = 0;
   IMFTransform *mft = nullptr;
   IMFMediaEventGenerator *events = nullptr;
   std::atomic<int> credits{0};               // frames the encoder asked for
   bool mfStarted = false;
   bool failed = false;                       // the encoder could not be made: no video this session
   uint64_t lastFrameUs = 0;
   bool bltFailLogged = false, inputFailLogged = false;   // each said once in the log
   int busySkips = 0;

   // ---- the game's sound (PROTOCOL.md AUDIO_CONFIG 0x12 / AUDIO 0x13: PCM s16le stereo, 10 ms a message) ----
   std::mutex alock;
   std::string abuf;                          // s16 stereo waiting to fill a 10 ms message
   unsigned aRate = 0;                        // the rate the phone was told (0 = tell it again)
   uint64_t aFrames = 0;                      // stereo frames sent since the phone came (the pts)
   std::atomic<bool> aNewPhone{false};
   bool aLogged = false;
   void Audio(const void *data, size_t bytes, bool isFloat, unsigned rate) {
      if (!connected || !rate) return;
      std::lock_guard<std::mutex> l(alock);
      if (aNewPhone.exchange(false)) {
         aRate = 0;
         aFrames = 0;
         abuf.clear();
      }
      if (rate != aRate) {
         abuf.clear();
         uint8_t cfg[6] = {2, uint8_t(rate), uint8_t(rate >> 8), uint8_t(rate >> 16), uint8_t(rate >> 24), 2};
         Send(Msg(0x12, cfg, 6), false);
         aRate = rate;
         if (!aLogged) Log(Fmt("sound sent to the phone (%u Hz, stereo)", rate));
         aLogged = true;
      }
      if (isFloat) {
         const float *f = (const float *)data;
         size_t n = bytes / sizeof(float);
         size_t at = abuf.size();
         abuf.resize(at + n * 2);
         int16_t *o = (int16_t *)&abuf[at];
         for (size_t i = 0; i < n; i++) {
            float v = f[i] * 32767.0f;
            o[i] = int16_t(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)v);
         }
      } else {
         abuf.append((const char *)data, bytes & ~size_t(3));
      }
      const size_t chunk = size_t(rate / 100) * 4;   // 10 ms of s16 stereo
      while (abuf.size() >= chunk) {
         std::string body(8, '\0');
         uint64_t pts = aFrames * 1000000ull / rate;
         memcpy(&body[0], &pts, 8);
         body.append(abuf, 0, chunk);
         abuf.erase(0, chunk);
         aFrames += chunk / 4;
         Send(Msg(0x13, body.data(), body.size()), false);
      }
   }

   // ---- stats from the phone ----
   uint32_t phoneDecoded = 0, phoneDropped = 0;
   uint16_t phoneDelay = 0;
   uint64_t sentFrames = 0, sentBytes = 0;

   void Send(std::string m, bool video) {
      std::lock_guard<std::mutex> l(qlock);
      if (video && queued > kMaxQueued) {
         // the network is behind: throw away what waits, the next frame is a key frame
         for (auto it = queue.begin(); it != queue.end();) {
            if (uint8_t((*it)[0]) == 0x11) {
               queued -= it->size();
               it = queue.erase(it);
            } else {
               ++it;
            }
         }
         wantKey = true;
         return;
      }
      queued += m.size();
      queue.push_back(std::move(m));
      qwake.notify_one();
   }

   void SendLoop() {
      while (running) {
         std::string m;
         {
            std::unique_lock<std::mutex> l(qlock);
            qwake.wait_for(l, std::chrono::milliseconds(100), [&] { return !queue.empty() || !running; });
            if (queue.empty()) continue;
            m = std::move(queue.front());
            queue.pop_front();
            queued -= m.size();
         }
         SOCKET s;
         {
            std::lock_guard<std::mutex> l(sockLock);
            s = phone;
            sendingOn = s;
         }
         if (s == INVALID_SOCKET) continue;
         size_t off = 0;
         while (off < m.size()) {
            int n = send(s, m.data() + off, int(m.size() - off), 0);
            if (n <= 0) break;
            off += size_t(n);
         }
         sendingOn = INVALID_SOCKET;
      }
   }

   bool RecvAll(SOCKET s, void *buf, size_t len) {
      char *p = (char *)buf;
      while (len) {
         int n = recv(s, p, int(len), 0);
         if (n <= 0) return false;
         p += n;
         len -= size_t(n);
      }
      return true;
   }

   void NetLoop() {
      uint64_t deadline = NowUs() + 20000000ull;   // the first phone has 20 s
      bool ever = false;
      while (running) {
         fd_set r;
         FD_ZERO(&r);
         FD_SET(listener, &r);   // closed only by this thread, at the end
         timeval tv{0, 300000};
         if (select(0, &r, nullptr, nullptr, &tv) <= 0) {
            if (lostAt && NowUs() - lostAt > 120000000ull && !quit) {
               Log("the phone did not come back within 2 minutes: the game closes");
               quit = true;
            }
            if (!ever && NowUs() > deadline) {
               // Game Vault is closed while the game runs, so no phone can ask for it again: back to Game Vault
               // instead of a game nobody can reach (1.22.2.211: a phone that never came left the Xbox there)
               Log("no phone came within 20 s: the game closes");
               ever = true;
               quit = true;
            }
            continue;
         }
         SOCKET c = accept(listener, nullptr, nullptr);
         if (c == INVALID_SOCKET) continue;
         if (!running) {
            closesocket(c);
            break;
         }
         // a connection that sends nothing must not hold up stop() (1.22.2.65: a quit waited on one until the
         // console ended RetroArch): stop() shuts it, and it gets 2 s to say hello
         {
            std::lock_guard<std::mutex> l(sockLock);
            pending = c;
         }
         DWORD ms = 2000;
         setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
         BOOL nd = TRUE;
         setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof nd);
         int sb = 1 << 20;
         setsockopt(c, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof sb);
         uint8_t head[5];
         std::string hello;
         if (RecvAll(c, head, 5) && head[0] == 0x01) {
            uint32_t n;
            memcpy(&n, head + 1, 4);
            if (n < 64) {
               hello.resize(n);
               if (!RecvAll(c, &hello[0], n)) hello.clear();
            }
         }
         bool ok = hello == "GVRP1 " + token && running;
         if (!ok) {
            Drop(pending, c);
            if (running) Log("a connection without the right token was closed");
            continue;
         }
         {
            std::lock_guard<std::mutex> l(sockLock);
            pending = INVALID_SOCKET;
            phone = c;
         }
         ever = true;
         ms = 2500;   // the phone sends its controller at least every 100 ms
         setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
         {
            std::lock_guard<std::mutex> l(qlock);
            queue.clear();
            queued = 0;
         }
         needConfig = true;
         wantKey = true;
         aNewPhone = true;
         connected = true;
         lostAt = 0;
         Log("phone connected");
         Read(c);
         connected = false;
         if (!quit) lostAt = NowUs();
         Drop(phone, c);
         {
            std::lock_guard<std::mutex> l(padLock);
            pad = {};
         }
         Log(Fmt("phone gone (sent %llu frames, %llu KB; phone showed %u, dropped %u, %u ms to screen)",
                 (unsigned long long)sentFrames, (unsigned long long)(sentBytes >> 10), phoneDecoded, phoneDropped,
                 phoneDelay));
      }
      closesocket(listener);
      listener = INVALID_SOCKET;
   }

   void Read(SOCKET c) {
      while (running) {
         uint8_t head[5];
         if (!RecvAll(c, head, 5)) return;
         uint32_t n;
         memcpy(&n, head + 1, 4);
         if (n > 4096) return;
         uint8_t body[4096];
         if (n && !RecvAll(c, body, n)) return;
         switch (head[0]) {
         case 0x20:
            if (n >= 12) {
               std::lock_guard<std::mutex> l(padLock);
               memcpy(&pad.buttons, body, 2);
               padLatched |= pad.buttons;
               pad.lt = body[2];
               pad.rt = body[3];
               memcpy(&pad.lx, body + 4, 2);
               memcpy(&pad.ly, body + 6, 2);
               memcpy(&pad.rx, body + 8, 2);
               memcpy(&pad.ry, body + 10, 2);
               padAt = NowUs();
            }
            break;
         case 0x21: wantKey = true; break;
         case 0x22:
            Log("the phone closed the game");
            quit = true;
            return;
         case 0x23:
            if (n >= 10) {
               memcpy(&phoneDecoded, body, 4);
               memcpy(&phoneDropped, body + 4, 4);
               memcpy(&phoneDelay, body + 8, 2);
            }
            break;
         default: break;
         }
      }
   }

   // ---- the encoder ----
   bool MakeEncoder() {
      HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
      if (FAILED(hr)) return Log(Fmt("Media Foundation did not start (0x%08lx)", hr)), false;
      mfStarted = true;
      hr = MFCreateDXGIDeviceManager(&mgrToken, &mgr);
      if (SUCCEEDED(hr)) hr = mgr->ResetDevice(dev, mgrToken);
      if (FAILED(hr)) return Log(Fmt("no device manager (0x%08lx)", hr)), false;
      MFT_REGISTER_TYPE_INFO out = {MFMediaType_Video, MFVideoFormat_H264};
      IMFActivate **acts = nullptr;
      UINT32 n = 0;
      MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &out,
                &acts, &n);
      if (!n) return Log("no hardware H.264 encoder"), false;
      hr = acts[0]->ActivateObject(IID_PPV_ARGS(&mft));
      for (UINT32 i = 0; i < n; i++) acts[i]->Release();
      CoTaskMemFree(acts);
      if (FAILED(hr)) return Log(Fmt("encoder did not start (0x%08lx)", hr)), false;
      IMFAttributes *at = nullptr;
      if (SUCCEEDED(mft->GetAttributes(&at))) {
         at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
         at->SetUINT32(MF_LOW_LATENCY, TRUE);
         Rel(at);
      }
      hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr);
      if (FAILED(hr)) return Log(Fmt("encoder refuses GPU frames (0x%08lx)", hr)), false;
      ICodecAPI *api = nullptr;
      if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&api)))) {
         VARIANT v;
         VariantInit(&v);
         v.vt = VT_BOOL;
         v.boolVal = VARIANT_TRUE;
         api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
         v.vt = VT_UI4;
         v.ulVal = eAVEncCommonRateControlMode_CBR;
         api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
         v.ulVal = kBitrate;
         api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
         v.ulVal = 120;
         api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
         v.ulVal = 0;
         api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
         Rel(api);
      }
      IMFMediaType *t = nullptr;
      MFCreateMediaType(&t);
      t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
      t->SetUINT32(MF_MT_AVG_BITRATE, kBitrate);
      MFSetAttributeSize(t, MF_MT_FRAME_SIZE, kW, kH);
      MFSetAttributeRatio(t, MF_MT_FRAME_RATE, 60, 1);
      MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
      t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
      // Constrained Baseline first: no CABAC, and encoders then number pictures in decoding order (type 2), which
      // every phone decoder shows at once; Main when the encoder does not take it
      static const UINT32 profiles[] = {eAVEncH264VProfile_ConstrainedBase, eAVEncH264VProfile_Base, eAVEncH264VProfile_Main};
      for (UINT32 prof : profiles) {
         t->SetUINT32(MF_MT_MPEG2_PROFILE, prof);
         hr = mft->SetOutputType(0, t, 0);
         if (SUCCEEDED(hr)) {
            Log(Fmt("H.264 profile %u", prof));
            break;
         }
      }
      Rel(t);
      if (FAILED(hr)) return Log(Fmt("encoder output type (0x%08lx)", hr)), false;
      MFCreateMediaType(&t);
      t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
      MFSetAttributeSize(t, MF_MT_FRAME_SIZE, kW, kH);
      MFSetAttributeRatio(t, MF_MT_FRAME_RATE, 60, 1);
      MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
      t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
      hr = mft->SetInputType(0, t, 0);
      Rel(t);
      if (FAILED(hr)) return Log(Fmt("encoder input type (0x%08lx)", hr)), false;
      if (FAILED(mft->QueryInterface(IID_PPV_ARGS(&events)))) return Log("encoder is not asynchronous"), false;
      mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
      mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
      enc = std::thread([this] {
         try { EncLoop(); } catch (...) { Log("encoder thread stopped by an error"); }
         encDone = true;
      });
      Log("hardware H.264 encoder ready (1280x720, 60 fps, 10 Mbit/s)");
      return true;
   }

   void EncLoop() {
      while (running) {
         IMFMediaEvent *ev = nullptr;
         // with a wait limit, so stop() is never stuck here
         HRESULT hr = events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
         if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            Sleep(1);
            continue;
         }
         if (FAILED(hr)) break;
         MediaEventType type = MEUnknown;
         ev->GetType(&type);
         Rel(ev);
         if (type == METransformNeedInput) {
            credits++;
         } else if (type == METransformHaveOutput) {
            MFT_OUTPUT_DATA_BUFFER ob = {};
            DWORD st = 0;
            HRESULT h2;
            {
               std::lock_guard<std::mutex> l(gpuLock);
               h2 = mft->ProcessOutput(0, 1, &ob, &st);
            }
            if (SUCCEEDED(h2) && ob.pSample) {
               LONGLONG ts = 0;
               ob.pSample->GetSampleTime(&ts);
               UINT32 key = 0;
               ob.pSample->GetUINT32(MFSampleExtension_CleanPoint, &key);
               IMFMediaBuffer *b = nullptr;
               if (SUCCEEDED(ob.pSample->ConvertToContiguousBuffer(&b))) {
                  BYTE *p = nullptr;
                  DWORD len = 0;
                  if (SUCCEEDED(b->Lock(&p, nullptr, &len))) {
                     std::string au = key ? FixAccessUnit(p, len) : std::string((const char *)p, len);
                     std::string body(9, '\0');
                     uint64_t pts = uint64_t(ts / 10);
                     memcpy(&body[0], &pts, 8);
                     body[8] = char(key ? 1 : 0);
                     body += au;
                     b->Unlock();
                     if (connected) {
                        if (needConfig.exchange(false)) {
                           uint8_t cfg[6] = {1, uint8_t(kW & 0xff), uint8_t(kW >> 8), uint8_t(kH & 0xff),
                                             uint8_t(kH >> 8), 60};
                           Send(Msg(0x10, cfg, 6), false);
                        }
                        if (!sentFrames) Log(Fmt("first frame sent (%lu bytes%s)", (unsigned long)len, key ? ", key frame" : ""));
                        sentFrames++;
                        sentBytes += len;
                        Send(Msg(0x11, body.data(), body.size()), true);
                     }
                  }
                  Rel(b);
               }
            }
            if (ob.pEvents) ob.pEvents->Release();
            if (ob.pSample) ob.pSample->Release();
         }
      }
   }

   // ---- the drawing thread's part ----
   bool Prepare(ID3D11Device *d, ID3D11DeviceContext *c, ID3D11Texture2D *src) {
      D3D11_TEXTURE2D_DESC sd;
      src->GetDesc(&sd);
      if (dev && dev != d) {
         Log("the game's device changed; stream stopped");
         failed = true;
         return false;
      }
      if (!dev) {
         dev = d;
         ctx = c;
         dev->AddRef();
         ctx->AddRef();
         ID3D10Multithread *mt = nullptr;
         if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&mt)))) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
         }
         if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&vdev))) || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&vctx)))) {
            Log("the game's device has no video support");
            failed = true;
            return false;
         }
         for (int i = 0; i < kRing; i++) {
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = kW;
            td.Height = kH;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &nv12[i]))) {
               Log("no NV12 texture");
               failed = true;
               return false;
            }
         }
         if (!MakeEncoder()) {
            failed = true;
            return false;
         }
      }
      if (copy && (copyW != sd.Width || copyH != sd.Height || copyFmt != sd.Format)) {
         Rel(copyView);
         Rel(copy);
         for (int i = 0; i < kRing; i++) Rel(nv12View[i]);
         Rel(vp);
         Rel(vpe);
      }
      if (!copy) {
         D3D11_TEXTURE2D_DESC td = {};
         td.Width = sd.Width;
         td.Height = sd.Height;
         td.MipLevels = 1;
         td.ArraySize = 1;
         td.Format = sd.Format;
         td.SampleDesc.Count = 1;
         td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
         if (FAILED(dev->CreateTexture2D(&td, nullptr, &copy))) return false;
         copyW = sd.Width;
         copyH = sd.Height;
         copyFmt = sd.Format;
         D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
         cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
         cd.InputWidth = sd.Width;
         cd.InputHeight = sd.Height;
         cd.OutputWidth = kW;
         cd.OutputHeight = kH;
         cd.InputFrameRate = {60, 1};
         cd.OutputFrameRate = {60, 1};
         cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
         HRESULT hr = vdev->CreateVideoProcessorEnumerator(&cd, &vpe);
         if (SUCCEEDED(hr)) hr = vdev->CreateVideoProcessor(vpe, 0, &vp);
         D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv = {0, D3D11_VPIV_DIMENSION_TEXTURE2D, {0, 0}};
         if (SUCCEEDED(hr)) hr = vdev->CreateVideoProcessorInputView(copy, vpe, &iv, &copyView);
         D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov = {D3D11_VPOV_DIMENSION_TEXTURE2D};
         for (int i = 0; i < kRing && SUCCEEDED(hr); i++)
            hr = vdev->CreateVideoProcessorOutputView(nv12[i], vpe, &ov, &nv12View[i]);
         if (FAILED(hr)) {
            Log(Fmt("colour conversion for %ux%u (format %d) failed (0x%08lx)", sd.Width, sd.Height, int(sd.Format), hr));
            failed = true;
            return false;
         }
         Log(Fmt("picture %ux%u is sent as 1280x720", sd.Width, sd.Height));
      }
      return true;
   }

   // a frame would be taken now (cheap): lets a GL or D3D12 renderer skip its read-back when it would be thrown away
   bool WantsFrame() {
      if (!connected || failed || quit) return false;
      if (NowUs() - lastFrameUs < 15000) return false;
      return !dev || credits > 0;
   }

   void Frame(ID3D11Device *d, ID3D11DeviceContext *c, ID3D11Texture2D *src) {
      if (!connected || failed || quit) return;
      uint64_t now = NowUs();
      if (now - lastFrameUs < 15000) return;   // at most about 60 a second
      std::lock_guard<std::mutex> l(gpuLock);
      if (!Prepare(d, c, src)) return;
      if (credits <= 0) {                      // the encoder is still busy: this frame is skipped
         if (++busySkips == 180 && !sentFrames) Log("the encoder has not asked for a frame in 3 s");
         return;
      }
      lastFrameUs = now;
      c->CopyResource(copy, src);
      int i = ringNext;
      ringNext = (ringNext + 1) % kRing;
      D3D11_VIDEO_PROCESSOR_STREAM st = {};
      st.Enable = TRUE;
      st.pInputSurface = copyView;
      HRESULT bh = vctx->VideoProcessorBlt(vp, nv12View[i], 0, 1, &st);
      if (FAILED(bh)) {
         if (!bltFailLogged) bltFailLogged = true, Log(Fmt("colour conversion of a frame failed (0x%08lx)", bh));
         return;
      }
      if (wantKey.exchange(false)) {
         ICodecAPI *api = nullptr;
         if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&api)))) {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = 1;
            api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
            Rel(api);
         }
      }
      IMFSample *s = nullptr;
      IMFMediaBuffer *b = nullptr;
      MFCreateSample(&s);
      if (SUCCEEDED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12[i], 0, FALSE, &b))) {
         s->AddBuffer(b);
         s->SetSampleTime(LONGLONG(now) * 10);
         s->SetSampleDuration(166667);
         HRESULT ih = mft->ProcessInput(0, s, 0);
         if (SUCCEEDED(ih)) credits--;
         else if (!inputFailLogged) inputFailLogged = true, Log(Fmt("the encoder refused a frame (0x%08lx)", ih));
      }
      Rel(b);
      Rel(s);
   }

   void Free() {
      if (mft) {
         mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
         mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
      }
      if (events) {
         IMFShutdown *sh = nullptr;
         if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&sh)))) {
            sh->Shutdown();
            sh->Release();
         }
      }
      Log("stop: encoder shut down");
      Rel(events);
      Rel(mft);
      Rel(mgr);
      Log("stop: encoder released");
      for (int i = 0; i < kRing; i++) {
         Rel(nv12View[i]);
         Rel(nv12[i]);
      }
      Rel(copyView);
      Rel(copy);
      Rel(vp);
      Rel(vpe);
      Rel(vctx);
      Rel(vdev);
      Rel(ctx);
      Rel(dev);
      if (mfStarted) MFShutdown();
      mfStarted = false;
   }
};

Host *g_host = nullptr;
std::mutex g_hostLock;

}  // namespace

extern "C" {

void gvrp_set_log(void (*log)(const char *line)) { g_log = log; }

bool gvrp_start(int port, const char *token) {
   std::lock_guard<std::mutex> l(g_hostLock);
   if (g_host || port < 1024 || port > 65535 || !token || strlen(token) != 32) return false;
   WSADATA wsa;
   WSAStartup(MAKEWORD(2, 2), &wsa);
   SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
   if (s == INVALID_SOCKET) return false;
   sockaddr_in a{};
   a.sin_family = AF_INET;
   a.sin_port = htons(uint16_t(port));
   a.sin_addr.s_addr = htonl(INADDR_ANY);
   if (bind(s, (sockaddr *)&a, sizeof a) || listen(s, 2)) {
      Log(Fmt("port %d could not be opened (error %d)", port, WSAGetLastError()));
      closesocket(s);
      return false;
   }
   Host *h = new Host;
   h->port = port;
   h->token = token;
   h->listener = s;
   h->running = true;
   // an error in a thread of ours must never end the game (an uncaught exception there ends the whole app)
   h->net = std::thread([h] {
      try { h->NetLoop(); } catch (...) { Log("network thread stopped by an error"); }
      h->netDone = true;
   });
   h->sender = std::thread([h] {
      try { h->SendLoop(); } catch (...) { Log("sender thread stopped by an error"); }
      h->senderDone = true;
   });
   g_host = h;
   Log(Fmt("waiting for the phone on port %d", port));
   return true;
}

// Each entry point holds g_hostLock while it uses the host: with RetroArch's threaded video (a menu setting) the
// picture and the controllers come from other threads than the one that stops the stream.
void gvrp_log(const char *line) {
   if (line) Log(line);
}

bool gvrp_wants_frame(void) {
   std::lock_guard<std::mutex> l(g_hostLock);
   return g_host && g_host->WantsFrame();
}

// pictures from memory (GL/D3D12 renderers read their frame back): uploaded to a D3D11 device of the library's own
// (made once, kept for the life of the process) and sent like any other frame
static ID3D11Device *g_memDev = nullptr;
static ID3D11DeviceContext *g_memCtx = nullptr;
static ID3D11Texture2D *g_memTex = nullptr;
static int g_memW = 0, g_memH = 0;
static DXGI_FORMAT g_memFmt = DXGI_FORMAT_UNKNOWN;
static std::vector<uint8_t> g_memFlip;
static bool g_memFailed = false;

static void FrameFromMemory(const void *pixels, int w, int h, int stride, int bottom_up, DXGI_FORMAT fmt);
void gvrp_frame_rgba(const void *pixels, int w, int h, int stride, int bottom_up) {
   FrameFromMemory(pixels, w, h, stride, bottom_up, DXGI_FORMAT_R8G8B8A8_UNORM);
}
void gvrp_frame_bgra(const void *bgra, int width, int height, int pitch) {
   FrameFromMemory(bgra, width, height, pitch, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
}
static void FrameFromMemory(const void *pixels, int w, int h, int stride, int bottom_up, DXGI_FORMAT fmt) {
   std::lock_guard<std::mutex> l(g_hostLock);
   Host *host = g_host;
   if (!host || !pixels || w <= 0 || h <= 0 || g_memFailed) return;
   if (!g_memDev) {
      D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 2,
                                   D3D11_SDK_VERSION, &g_memDev, nullptr, &g_memCtx))) {
         g_memFailed = true;
         Log("no D3D11 device for pictures from memory: no picture this time");
         return;
      }
      Log("pictures come from memory (OpenGL or D3D12 game)");
   }
   if (!g_memTex || w != g_memW || h != g_memH || fmt != g_memFmt) {
      if (g_memTex) g_memTex->Release(), g_memTex = nullptr;
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = UINT(w);
      td.Height = UINT(h);
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = fmt;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      if (FAILED(g_memDev->CreateTexture2D(&td, nullptr, &g_memTex))) return;
      g_memFmt = fmt;
      g_memW = w;
      g_memH = h;
   }
   const uint8_t *src = (const uint8_t *)pixels;
   UINT pitch = UINT(stride);
   if (bottom_up) {   // OpenGL's rows start at the bottom
      g_memFlip.resize(size_t(w) * 4 * h);
      for (int y = 0; y < h; y++)
         memcpy(&g_memFlip[size_t(y) * w * 4], src + size_t(h - 1 - y) * stride, size_t(w) * 4);
      src = g_memFlip.data();
      pitch = UINT(w * 4);
   }
   g_memCtx->UpdateSubresource(g_memTex, 0, nullptr, src, pitch, 0);
   host->Frame(g_memDev, g_memCtx, g_memTex);
}

void gvrp_audio(const void *data, size_t bytes, int is_float, unsigned rate) {
   std::lock_guard<std::mutex> l(g_hostLock);
   Host *h = g_host;
   if (h && data && bytes) h->Audio(data, bytes, is_float != 0, rate);
}

void gvrp_frame_d3d11(void *device, void *context, void *texture) {
   std::lock_guard<std::mutex> l(g_hostLock);
   Host *h = g_host;
   if (h && device && context && texture)
      h->Frame((ID3D11Device *)device, (ID3D11DeviceContext *)context, (ID3D11Texture2D *)texture);
}

bool gvrp_pad(gvrp_pad_state *out) {
   std::lock_guard<std::mutex> hl(g_hostLock);
   Host *h = g_host;
   gvrp_pad_state p{};
   bool ok = false;
   if (h && h->connected) {
      std::lock_guard<std::mutex> l(h->padLock);
      if (NowUs() - h->padAt < 2000000) {
         p = h->pad;
         p.buttons |= h->padLatched;
         h->padLatched = 0;
         ok = true;
      }
   }
   if (out) *out = p;
   return ok;
}

bool gvrp_quit_requested(void) {
   std::lock_guard<std::mutex> l(g_hostLock);
   return g_host && g_host->quit;
}

bool gvrp_active(void) {
   std::lock_guard<std::mutex> l(g_hostLock);
   return g_host && g_host->connected;
}

void gvrp_stop(void) {
   Host *h;
   {
      std::lock_guard<std::mutex> l(g_hostLock);
      h = g_host;
      g_host = nullptr;
   }
   if (!h) return;
   // the threads must not call back into RetroArch while they end: a network thread died in the log callback at
   // the phone's quit (crash dumps of 1.22.2.67-.70); the callback comes back once they have all ended
   auto log = g_log.exchange(nullptr);
   h->running = false;
   h->qwake.notify_all();
   {
      // the network thread closes these, only after taking them out under this lock: here they are still open
      std::lock_guard<std::mutex> l(h->sockLock);
      if (h->phone != INVALID_SOCKET) {
         std::string m = Msg(0x1F, "closed", 6);
         send(h->phone, m.data(), int(m.size()), 0);
         shutdown(h->phone, SD_BOTH);
      }
      if (h->pending != INVALID_SOCKET) shutdown(h->pending, SD_BOTH);
   }
   // Each thread gets 1 s to end; one that does not is left behind (and the host with it: a few MB until the app
   // closes). A quit from the phone waited here on the network thread until the console ended RetroArch
   // (1.22.2.64-66), so Game Vault never came back.
   bool all = true;
   auto finish = [&](std::thread &t, std::atomic<bool> &done, const char *name) {
      if (!t.joinable()) return;
      for (int i = 0; i < 100 && !done; i++) Sleep(10);
      if (done) t.join();
      else {
         Log(Fmt("stop: the %s thread did not end; left behind", name));
         t.detach();
         all = false;
      }
   };
   finish(h->net, h->netDone, "network");
   finish(h->sender, h->senderDone, "sender");
   finish(h->enc, h->encDone, "encoder");
   if (all) {
      h->Free();
      delete h;
      g_log = log;
   } else if (log) {
      log("remote play: stop: a thread did not end in time");
   }
   Log("stop: done");
}

}  // extern "C"
