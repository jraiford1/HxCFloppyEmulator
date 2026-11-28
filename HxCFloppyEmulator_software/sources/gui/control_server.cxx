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
// File : control_server.cxx
// Contains: Local control API for the track analyzer.
//
// A small HTTP/1.1 server on 127.0.0.1, started only when the environment
// asks for it (HXC_CONTROL_PORT + HXC_CONTROL_TOKEN). Every request must carry
// the token in an X-HxC-Token header. Requests are served one at a time.
// Anything that touches FLTK widgets runs on the main thread (Fl::awake).
//
// Read only by design. There is no route to the USB emulator, to a floppy
// drive, to the floppy dump window, to an image export, or to a file system
// write. Host files are only ever created new (never overwritten), and never
// inside the folders listed in HXC_CONTROL_PROTECT.
//
// Environment:
//   HXC_CONTROL_PORT      TCP port on 127.0.0.1 (0 = pick a free one)
//   HXC_CONTROL_TOKEN     shared secret, at least 16 characters
//   HXC_CONTROL_READYFILE optional: JSON {host,port,pid,api} written once listening
//   HXC_CONTROL_PROTECT   optional: ':'-separated folders never written to
///////////////////////////////////////////////////////////////////////////////////

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <string>
#include <vector>
#include <map>
#include <functional>
#include <algorithm>

// Full floppy structures (tracks, sides, flux streams): read only access.
#include "internal_floppy.h"

#include "fl_includes.h"
#include <FL/Fl_Image_Surface.H>

#include <zlib.h>

#include "batch_converter_window.h"
#include "filesystem_generator_window.h"
#include "floppy_dump_window.h"
#include "floppy_infos_window.h"
#include "floppy_streamer_window.h"
#include "rawfile_loader_window.h"
#include "sdhxcfecfg_window.h"
#include "usbhxcfecfg_window.h"
#include "log_gui.h"
#include "about_gui.h"
#include "edittool_window.h"
#include "parameters_gui.h"
#include "cb_floppy_infos_window.h"

#include "libhxcfe.h"
#include "libhxcadaptor.h"
#include "usb_hxcfloppyemulator.h"

#include "main.h"
#include "loader.h"
#include "main_gui.h"
#include "version.h"

#include "control_server.h"

extern s_gui_context * guicontext;

// From cb_floppy_infos_window.cxx
void update_graph(floppy_infos_window * w);

// From libhxcfe (tracks/display_track.c, stream_analyzer): the same timing the
// track view uses to place sectors, so positions here match the picture.
extern "C" float getOffsetTiming(HXCFE_SIDE *currentside,int offset,float timingoffset,int start);

#define CONTROL_API_VERSION 1
#define MAX_HEADER_SIZE (32*1024)
#define MAX_BODY_SIZE (1024*1024)
#define RENDER_TIMEOUT_MS (180*1000)

static std::string g_token;

#include <sys/time.h>
#include <time.h>
#include <stdarg.h>

static double now_ms()
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

// Timestamped log line on stderr: "HH:MM:SS.mmm HxC control: ..."
static void clog(const char * fmt, ...)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	struct tm tmv;
	localtime_r(&tv.tv_sec, &tmv);
	char ts[32];
	strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
	fprintf(stderr, "%s.%03d HxC control: ", ts, (int)(tv.tv_usec / 1000));
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	fflush(stderr);
}
static std::string g_readyfile;
static std::vector<std::string> g_protected;
static int g_listen_fd = -1;
static Main_Window * g_mw = NULL;

// Set when a file-system request got stuck in libhxcfe (see run_fs)
static volatile bool g_fs_wedged = false;
static int g_fs_timeout_ms = 20000;

// What this API opened last (so status can report the full path and loader)
static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static void * g_opened_fp = NULL;
static std::string g_opened_path;
static std::string g_opened_loader;

///////////////////////////////////////////////////////////////////////////////
// Small JSON writer
///////////////////////////////////////////////////////////////////////////////

static bool utf8_valid_at(const unsigned char * s, size_t len, size_t i, size_t * n)
{
	unsigned char c = s[i];
	size_t need;
	if(c < 0x80) { *n = 1; return true; }
	else if((c & 0xE0) == 0xC0) need = 1;
	else if((c & 0xF0) == 0xE0) need = 2;
	else if((c & 0xF8) == 0xF0) need = 3;
	else return false;
	if(i + need >= len) return false;
	for(size_t k = 1; k <= need; k++)
	{
		if((s[i+k] & 0xC0) != 0x80) return false;
	}
	*n = need + 1;
	return true;
}

static std::string jstr(const std::string & in)
{
	std::string out = "\"";
	const unsigned char * s = (const unsigned char *)in.data();
	size_t len = in.size();
	char tmp[8];
	size_t i = 0;
	while(i < len)
	{
		unsigned char c = s[i];
		size_t n;
		if(c == '"') { out += "\\\""; i++; }
		else if(c == '\\') { out += "\\\\"; i++; }
		else if(c == '\n') { out += "\\n"; i++; }
		else if(c == '\r') { out += "\\r"; i++; }
		else if(c == '\t') { out += "\\t"; i++; }
		else if(c < 0x20) { snprintf(tmp, sizeof(tmp), "\\u%04x", c); out += tmp; i++; }
		else if(c < 0x80) { out += (char)c; i++; }
		else if(utf8_valid_at(s, len, i, &n)) { out.append((const char*)s + i, n); i += n; }
		else { snprintf(tmp, sizeof(tmp), "\\u%04x", c); out += tmp; i++; } // treat as Latin-1
	}
	out += "\"";
	return out;
}

static std::string jnum(double v)
{
	char tmp[64];
	if(v == floor(v) && fabs(v) < 1e15)
		snprintf(tmp, sizeof(tmp), "%.0f", v);
	else
		snprintf(tmp, sizeof(tmp), "%.3f", v);
	return tmp;
}

static std::string jint(long long v)
{
	char tmp[32];
	snprintf(tmp, sizeof(tmp), "%lld", v);
	return tmp;
}

static std::string jbool(bool b) { return b ? "true" : "false"; }

class JObj
{
	std::string body;
	void sep() { if(!body.empty()) body += ","; }
public:
	JObj & raw(const char * k, const std::string & v) { sep(); body += jstr(k) + ":" + v; return *this; }
	JObj & s(const char * k, const std::string & v) { return raw(k, jstr(v)); }
	JObj & n(const char * k, double v) { return raw(k, jnum(v)); }
	JObj & i(const char * k, long long v) { return raw(k, jint(v)); }
	JObj & b(const char * k, bool v) { return raw(k, jbool(v)); }
	JObj & null(const char * k) { return raw(k, "null"); }
	std::string str() const { return "{" + body + "}"; }
};

class JArr
{
	std::string body;
public:
	JArr & raw(const std::string & v) { if(!body.empty()) body += ","; body += v; return *this; }
	JArr & s(const std::string & v) { return raw(jstr(v)); }
	JArr & n(double v) { return raw(jnum(v)); }
	std::string str() const { return "[" + body + "]"; }
};

///////////////////////////////////////////////////////////////////////////////
// Requests and responses
///////////////////////////////////////////////////////////////////////////////

typedef std::map<std::string, std::string> Params;

struct Reply
{
	int status;
	std::string body;
};

static Reply ok(JObj o)
{
	Reply r;
	o.b("ok", true);
	r.status = 200;
	r.body = o.str();
	return r;
}

static Reply err(int status, const std::string & msg)
{
	Reply r;
	JObj o;
	o.b("ok", false).s("error", msg);
	r.status = status;
	r.body = o.str();
	return r;
}

static bool has(const Params & p, const char * k)
{
	return p.find(k) != p.end();
}

static bool get_int(const Params & p, const char * k, long * out)
{
	Params::const_iterator it = p.find(k);
	if(it == p.end()) return false;
	const char * s = it->second.c_str();
	char * end;
	errno = 0;
	long v = strtol(s, &end, 10);
	if(!*s || *end || errno) return false;
	*out = v;
	return true;
}

static bool get_double(const Params & p, const char * k, double * out)
{
	Params::const_iterator it = p.find(k);
	if(it == p.end()) return false;
	const char * s = it->second.c_str();
	char * end;
	errno = 0;
	double v = strtod(s, &end);
	if(!*s || *end || errno || !isfinite(v)) return false;
	*out = v;
	return true;
}

static bool get_bool(const Params & p, const char * k, bool dflt)
{
	Params::const_iterator it = p.find(k);
	if(it == p.end()) return dflt;
	std::string v = it->second;
	std::transform(v.begin(), v.end(), v.begin(), ::tolower);
	return (v == "1" || v == "true" || v == "yes" || v == "on");
}

///////////////////////////////////////////////////////////////////////////////
// Main thread calls and render tracking
///////////////////////////////////////////////////////////////////////////////

struct MainCall
{
	std::function<void()> fn;
	bool done;
	pthread_mutex_t m;
	pthread_cond_t c;
};

static void main_call_cb(void * p)
{
	MainCall * mc = (MainCall *)p;
	mc->fn();
	pthread_mutex_lock(&mc->m);
	mc->done = true;
	pthread_cond_signal(&mc->c);
	pthread_mutex_unlock(&mc->m);
}

// Runs fn on the FLTK main thread and waits for it.
static void on_main(std::function<void()> fn)
{
	MainCall mc;
	mc.fn = fn;
	mc.done = false;
	pthread_mutex_init(&mc.m, NULL);
	pthread_cond_init(&mc.c, NULL);

	while(Fl::awake(main_call_cb, &mc) < 0)
		usleep(5000);

	pthread_mutex_lock(&mc.m);
	while(!mc.done)
		pthread_cond_wait(&mc.c, &mc.m);
	pthread_mutex_unlock(&mc.m);

	pthread_mutex_destroy(&mc.m);
	pthread_cond_destroy(&mc.c);
}

static floppy_infos_window * viewer()
{
	return g_mw ? g_mw->infos_window : NULL;
}

// Main thread: apply widget changes the way the window's own callback does and
// wake the render thread. Returns the render count to wait for.
static unsigned int trigger_render_main()
{
	unsigned int c0;
	int busy;

	hxc_entercriticalsection(guicontext->hxcfe, 1);
	busy = guicontext->updating;
	c0 = guicontext->render_count;
	hxc_leavecriticalsection(guicontext->hxcfe, 1);

	update_graph(viewer());
	hxc_setevent(guicontext->hxcfe, 10);

	return c0 + (busy ? 2 : 1);
}

// Server thread: wait until the render thread has finished a render that
// started after our change, and nothing else is pending.
//
// On POSIX, hxc_setevent() is a bare pthread_cond_signal: a wake-up sent while
// the render thread is busy is lost. So keep re-signalling every 100 ms until
// the render we wait for has happened. An extra render is harmless.
static bool wait_render(unsigned int target)
{
	int waited = 0;
	double t0 = now_ms();
	while(waited < RENDER_TIMEOUT_MS)
	{
		if( (int)(guicontext->render_count - target) >= 0 &&
			!guicontext->updating &&
			!guicontext->updatefloppyinfos &&
			!guicontext->trackviewerfloppy_updateneeded )
		{
			clog("render done (count %u, target %u) after %.0f ms", guicontext->render_count, target, now_ms() - t0);
			return true;
		}
		if(!(waited % 5000) && waited)
			clog("still waiting for render: count %u target %u updating %d updatefloppyinfos %d updateneeded %d",
				guicontext->render_count, target, guicontext->updating, guicontext->updatefloppyinfos,
				guicontext->trackviewerfloppy_updateneeded);
		usleep(10000);
		waited += 10;
		if(!(waited % 100))
			hxc_setevent(guicontext->hxcfe, 10);
	}
	clog("render wait timed out after %.0f ms", now_ms() - t0);
	return false;
}

///////////////////////////////////////////////////////////////////////////////
// PNG writer (8-bit RGB, zlib from the system). FLTK's own fl_write_png needs
// its bundled libpng, which upstream's FLTK build does not compile.
///////////////////////////////////////////////////////////////////////////////

static void put32(std::string & s, uint32_t v)
{
	s += (char)(v >> 24); s += (char)(v >> 16); s += (char)(v >> 8); s += (char)v;
}

static void png_chunk(std::string & out, const char * type, const std::string & data)
{
	put32(out, (uint32_t)data.size());
	std::string td = std::string(type, 4) + data;
	out += td;
	put32(out, (uint32_t)crc32(0, (const Bytef *)td.data(), (uInt)td.size()));
}

// Writes a new file only (O_EXCL). d = bytes per pixel (1, 3 or 4), ld = line stride.
static bool write_png(const std::string & path, const unsigned char * px, int w, int h, int d, int ld)
{
	if(!px || w <= 0 || h <= 0 || d <= 0) return false;
	if(!ld) ld = w * d;

	std::string raw;
	raw.reserve((size_t)(w * 3 + 1) * h);
	for(int y = 0; y < h; y++)
	{
		raw += '\0';   // filter: none
		const unsigned char * row = px + (size_t)y * ld;
		for(int x = 0; x < w; x++)
		{
			const unsigned char * p = row + (size_t)x * d;
			if(d >= 3) { raw += (char)p[0]; raw += (char)p[1]; raw += (char)p[2]; }
			else { raw += (char)p[0]; raw += (char)p[0]; raw += (char)p[0]; }
		}
	}

	uLongf zlen = compressBound((uLong)raw.size());
	std::string z(zlen, '\0');
	if(compress2((Bytef *)&z[0], &zlen, (const Bytef *)raw.data(), (uLong)raw.size(), 6) != Z_OK) return false;
	z.resize(zlen);

	std::string ihdr;
	put32(ihdr, (uint32_t)w);
	put32(ihdr, (uint32_t)h);
	ihdr += (char)8; ihdr += (char)2; ihdr += (char)0; ihdr += (char)0; ihdr += (char)0;

	std::string out = "\x89PNG\r\n\x1a\n";
	png_chunk(out, "IHDR", ihdr);
	png_chunk(out, "IDAT", z);
	png_chunk(out, "IEND", "");

	int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
	if(fd < 0) return false;
	size_t off = 0;
	while(off < out.size())
	{
		ssize_t n = write(fd, out.data() + off, out.size() - off);
		if(n <= 0) { close(fd); unlink(path.c_str()); return false; }
		off += n;
	}
	close(fd);
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Paths: absolute only, never inside a protected folder, never overwrite
///////////////////////////////////////////////////////////////////////////////

static std::vector<std::string> split_path(const std::string & p)
{
	std::vector<std::string> parts;
	size_t i = 0;
	while(i <= p.size())
	{
		size_t j = p.find('/', i);
		if(j == std::string::npos) j = p.size();
		std::string part = p.substr(i, j - i);
		if(!part.empty() && part != ".")
		{
			if(part == "..")
			{
				if(!parts.empty()) parts.pop_back();
			}
			else
				parts.push_back(part);
		}
		i = j + 1;
	}
	return parts;
}

// Lexically normalise, then resolve symlinks in the longest prefix that exists.
static std::string canonical(const std::string & path)
{
	std::vector<std::string> parts = split_path(path);
	size_t k = parts.size();
	char resolved[PATH_MAX];

	while(true)
	{
		std::string prefix = "/";
		for(size_t i = 0; i < k; i++)
		{
			if(i) prefix += "/";
			prefix += parts[i];
		}
		if(realpath(prefix.c_str(), resolved))
		{
			std::string out = resolved;
			for(size_t i = k; i < parts.size(); i++)
			{
				if(out.empty() || out[out.size()-1] != '/') out += "/";
				out += parts[i];
			}
			return out;
		}
		if(k == 0) break;
		k--;
	}

	std::string out;
	for(size_t i = 0; i < parts.size(); i++) out += "/" + parts[i];
	return out.empty() ? "/" : out;
}

static bool is_protected(const std::string & canon)
{
	for(size_t i = 0; i < g_protected.size(); i++)
	{
		const std::string & p = g_protected[i];
		if(canon == p) return true;
		if(canon.size() > p.size() && canon.compare(0, p.size(), p) == 0 && canon[p.size()] == '/')
			return true;
	}
	return false;
}

static bool path_exists(const std::string & p)
{
	struct stat st;
	return lstat(p.c_str(), &st) == 0;
}

static bool mkdirs(const std::string & dir)
{
	std::vector<std::string> parts = split_path(dir);
	std::string cur;
	for(size_t i = 0; i < parts.size(); i++)
	{
		cur += "/" + parts[i];
		struct stat st;
		if(stat(cur.c_str(), &st) == 0)
		{
			if(!S_ISDIR(st.st_mode)) return false;
			continue;
		}
		if(mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
	}
	return true;
}

static std::string parent_of(const std::string & p)
{
	size_t k = p.find_last_of('/');
	if(k == std::string::npos || k == 0) return "/";
	return p.substr(0, k);
}

static std::string base_of(const std::string & p)
{
	size_t k = p.find_last_of('/');
	if(k == std::string::npos) return p;
	return p.substr(k + 1);
}

// Checks a destination for a new host file. On success fills canon.
static bool check_dest(const Params & p, const char * key, std::string & canon, Reply & r)
{
	Params::const_iterator it = p.find(key);
	if(it == p.end() || it->second.empty()) { r = err(400, std::string("missing ") + key); return false; }
	if(it->second[0] != '/') { r = err(400, std::string(key) + " must be an absolute path"); return false; }
	canon = canonical(it->second);
	if(is_protected(canon)) { r = err(403, std::string(key) + " is inside a protected folder"); return false; }
	if(path_exists(canon)) { r = err(409, std::string(key) + " already exists; nothing is overwritten"); return false; }
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Analyzers, view modes, encodings
///////////////////////////////////////////////////////////////////////////////

struct Analyzer
{
	const char * name;
	Fl_Light_Button * floppy_infos_window::* button;
	int encodings[4];
};

static const Analyzer analyzers[] =
{
	{ "iso_mfm",   &floppy_infos_window::iso_mfm_bt,   { ISOIBM_MFM_ENCODING, -1 } },
	{ "iso_fm",    &floppy_infos_window::iso_fm_bt,    { ISOIBM_FM_ENCODING, -1 } },
	{ "amiga_mfm", &floppy_infos_window::amiga_mfm_bt, { AMIGA_MFM_ENCODING, -1 } },
	{ "membrain",  &floppy_infos_window::membrain_bt,  { MEMBRAIN_MFM_ENCODING, -1 } },
	{ "tycom",     &floppy_infos_window::tycom_bt,     { TYCOM_FM_ENCODING, -1 } },
	{ "emu",       &floppy_infos_window::eemu_bt,      { EMU_FM_ENCODING, -1 } },
	{ "apple2",    &floppy_infos_window::apple2_bt,    { APPLEII_GCR1_ENCODING, APPLEII_GCR2_ENCODING, APPLEMAC_GCR_ENCODING, -1 } },
	{ "arburg",    &floppy_infos_window::arburg_bt,    { ARBURGDAT_ENCODING, ARBURGSYS_ENCODING, -1 } },
	{ "aed6200p",  &floppy_infos_window::aed6200p_bt,  { AED6200P_MFM_ENCODING, -1 } },
	{ "northstar", &floppy_infos_window::northstar_bt, { NORTHSTAR_HS_MFM_ENCODING, -1 } },
	{ "heathkit",  &floppy_infos_window::heathkit_bt,  { HEATHKIT_HS_FM_ENCODING, MICRALN_HS_FM_ENCODING, -1 } },
	{ "decrx02",   &floppy_infos_window::decrx02_bt,   { DEC_RX02_M2FM_ENCODING, -1 } },
	{ "c64",       &floppy_infos_window::c64_bt,       { C64_GCR_ENCODING, -1 } },
	{ "qd_mo5",    &floppy_infos_window::qd_mo5_bt,    { QD_MO5_ENCODING, -1 } },
	{ "victor9k",  &floppy_infos_window::victor9k_bt,  { VICTOR9K_GCR_ENCODING, -1 } },
	{ "centurion", &floppy_infos_window::centurion_bt, { CENTURION_MFM_ENCODING, -1 } },
};
#define NB_ANALYZERS ((int)(sizeof(analyzers)/sizeof(analyzers[0])))

static const char * sector_encoding_name(int enc)
{
	switch(enc)
	{
		case IBMFORMAT_SD:      return "IBM FM";
		case IBMFORMAT_DD:      return "IBM MFM";
		case ISOFORMAT_SD:      return "ISO FM";
		case ISOFORMAT_DD:      return "ISO MFM";
		case ISOFORMAT_DD11S:   return "ISO MFM 11S";
		case AMIGAFORMAT_DD:    return "Amiga MFM";
		case TYCOMFORMAT_SD:    return "TYCOM FM";
		case MEMBRAINFORMAT_DD: return "MEMBRAIN MFM";
		case EMUFORMAT_SD:      return "E-mu FM";
		case APPLE2_GCR5A3:     return "Apple II GCR 5A3";
		case APPLE2_GCR6A2:     return "Apple II GCR 6A2";
		case ARBURG_DAT:        return "Arburg DATA";
		case ARBURG_SYS:        return "Arburg SYSTEM";
		case UKNCFORMAT_DD:     return "UKNC MFM";
		case AED6200P_DD:       return "AED 6200P MFM";
		case NORTHSTAR_HS_DD:   return "Northstar MFM";
		case HEATHKIT_HS_SD:    return "Heathkit FM";
		case DECRX02_SDDD:      return "DEC RX02 M2FM";
		case APPLEMAC_GCR6A2:   return "Apple Macintosh GCR";
		case QD_MO5_MFM:        return "QD MO5";
		case C64_GCR:           return "C64 GCR";
		case VICTOR9K_GCR:      return "Victor 9000 GCR";
		case MICRALN_HS_SD:     return "Micral N FM";
		case CENTURION_DD:      return "Centurion MFM";
		default:                return "unknown";
	}
}

struct ModeAlias { const char * alias; int index; };
static const ModeAlias mode_aliases[] =
{
	{ "track", 0 }, { "stream", 1 }, { "stream_fat", 2 }, { "disk", 3 },
	{ "disk_35", 4 }, { "disk_525_96", 5 }, { "disk_525_48", 6 }, { "disk_8", 7 },
};

static std::vector<std::string> mode_names()
{
	std::vector<std::string> names;
	if(!guicontext->td) return names;
	for(int i = 0; i < 32; i++)
	{
		char * n = hxcfe_td_get_view_mode_name(guicontext->td, i);
		if(!n) break;
		names.push_back(n);
	}
	return names;
}

static int parse_mode(const std::string & v)
{
	std::vector<std::string> names = mode_names();
	char * end;
	long idx = strtol(v.c_str(), &end, 10);
	if(!v.empty() && !*end)
		return (idx >= 0 && idx < (long)names.size()) ? (int)idx : -1;
	std::string lv = v;
	std::transform(lv.begin(), lv.end(), lv.begin(), ::tolower);
	for(size_t i = 0; i < sizeof(mode_aliases)/sizeof(mode_aliases[0]); i++)
		if(lv == mode_aliases[i].alias) return mode_aliases[i].index;
	for(size_t i = 0; i < names.size(); i++)
	{
		std::string ln = names[i];
		std::transform(ln.begin(), ln.end(), ln.begin(), ::tolower);
		if(ln == lv) return (int)i;
	}
	return -1;
}

// x_time slider <-> microseconds (mirrors adjust_timescale in cb_floppy_infos_window.cxx)
static double slider_to_us(double slide)
{
	if(slide >= 250 * 1000)
		return slide - (250 * 1000) + 250;
	return (slide * 250) / (double)(250 * 1000);
}

static double us_to_slider(double us)
{
	if(us >= 250)
		return us - 250 + (250 * 1000);
	return us * 1000;
}

#define X_TIME_MIN_US 1.0
#define X_TIME_MAX_US 1000000.0

///////////////////////////////////////////////////////////////////////////////
// Floppy helpers (server thread; the floppy is only ever read)
///////////////////////////////////////////////////////////////////////////////

static HXCFE_SIDE * get_side(HXCFE_FLOPPY * fp, int track, int side)
{
	if(!fp || track < 0 || side < 0) return NULL;
	if(track >= fp->floppyNumberOfTrack) return NULL;
	if(!fp->tracks || !fp->tracks[track]) return NULL;
	if(side >= fp->tracks[track]->number_of_side) return NULL;
	return fp->tracks[track]->sides[side];
}

static double track_duration_us(HXCFE_SIDE * s)
{
	if(!s || s->tracklen <= 0) return 0;
	return getOffsetTiming(s, s->tracklen, 0, 0);
}

struct SectorInfo
{
	int id, cylinder, head, size, size_id, encoding;
	bool header_crc_ok, data_crc_ok, has_data, bad;
	uint32_t header_crc, data_crc;
	int start_cell, end_cell;
	double start_us, end_us;
};

static bool sector_is_bad(HXCFE * h, HXCFE_SECTCFG * sc)
{
	// Same rule as the disk view's bad sector count (countBadSectors)
	return !hxcfe_getSectorConfigEncoding(h, sc) ||
	       hxcfe_getSectorConfigDCRCStatus(h, sc) ||
	       !hxcfe_getSectorConfigInputData(h, sc);
}

static void analyzer_flags_main(bool * flags)
{
	floppy_infos_window * w = viewer();
	for(int i = 0; i < NB_ANALYZERS; i++)
		flags[i] = w ? ((w->*(analyzers[i].button))->value() != 0) : (i < 3);
}

static std::vector<SectorInfo> list_sectors(HXCFE_FLOPPY * fp, int track, int side, const bool * flags)
{
	std::vector<SectorInfo> out;
	HXCFE * h = guicontext->hxcfe;
	HXCFE_SIDE * s = get_side(fp, track, side);
	if(!s) return out;
	double dur = track_duration_us(s);

	for(int a = 0; a < NB_ANALYZERS; a++)
	{
		if(!flags[a]) continue;
		for(int e = 0; e < 4 && analyzers[a].encodings[e] >= 0; e++)
		{
			HXCFE_SECTORACCESS * ss = hxcfe_initSectorAccess(h, fp);
			if(!ss) continue;
			HXCFE_SECTCFG * sc;
			while((sc = hxcfe_getNextSector(ss, track, side, analyzers[a].encodings[e])))
			{
				SectorInfo si;
				si.id = hxcfe_getSectorConfigSectorID(h, sc);
				si.cylinder = hxcfe_getSectorConfigTrackID(h, sc);
				si.head = hxcfe_getSectorConfigSideID(h, sc);
				si.size = hxcfe_getSectorConfigSectorSize(h, sc);
				si.size_id = hxcfe_getSectorConfigSizeID(h, sc);
				si.encoding = hxcfe_getSectorConfigEncoding(h, sc);
				si.header_crc_ok = hxcfe_getSectorConfigHCRCStatus(h, sc) == 0;
				si.data_crc_ok = hxcfe_getSectorConfigDCRCStatus(h, sc) == 0;
				si.has_data = hxcfe_getSectorConfigInputData(h, sc) != NULL;
				si.bad = sector_is_bad(h, sc);
				si.header_crc = hxcfe_getSectorConfigHCRC(h, sc);
				si.data_crc = hxcfe_getSectorConfigDCRC(h, sc);
				si.start_cell = hxcfe_getSectorConfigStartSectorIndex(h, sc);
				si.end_cell = hxcfe_getSectorConfigEndSectorIndex(h, sc);
				si.start_us = getOffsetTiming(s, si.start_cell, 0, 0);
				si.end_us = getOffsetTiming(s, si.end_cell, 0, 0);
				if(si.end_cell < si.start_cell) si.end_us += dur;
				out.push_back(si);
				hxcfe_freeSectorConfig(ss, sc);
			}
			hxcfe_deinitSectorAccess(ss);
		}
	}

	std::sort(out.begin(), out.end(), [](const SectorInfo & a, const SectorInfo & b) { return a.start_cell < b.start_cell; });
	return out;
}

static std::string sector_json(const SectorInfo & s)
{
	JObj o;
	o.i("id", s.id).i("cylinder", s.cylinder).i("head", s.head).i("size", s.size).i("size_id", s.size_id)
	 .s("encoding", sector_encoding_name(s.encoding))
	 .b("header_crc_ok", s.header_crc_ok).b("data_crc_ok", s.data_crc_ok).b("has_data", s.has_data).b("bad", s.bad)
	 .i("header_crc", s.header_crc).i("data_crc", s.data_crc)
	 .i("start_cell", s.start_cell).i("end_cell", s.end_cell)
	 .n("start_us", s.start_us).n("end_us", s.end_us);
	return o.str();
}

static Reply need_floppy(HXCFE_FLOPPY ** fp)
{
	if(guicontext->loading) return err(409, "an image is still loading");
	*fp = (HXCFE_FLOPPY *)guicontext->loadedfloppy;
	if(!*fp) return err(409, "no image loaded");
	Reply r; r.status = 0;
	return r;
}

static Reply get_track_side(const Params & p, HXCFE_FLOPPY * fp, int * track, int * side, bool required)
{
	long t, s;
	Reply r; r.status = 0;
	bool ht = has(p, "track"), hs = has(p, "side");
	if(!ht || !hs)
	{
		if(required) return err(400, "track and side are required");
		return r;
	}
	if(!get_int(p, "track", &t) || !get_int(p, "side", &s)) return err(400, "track and side must be integers");
	if(t < 0 || t >= hxcfe_getNumberOfTrack(guicontext->hxcfe, fp)) return err(400, "track out of range");
	if(s < 0 || s >= hxcfe_getNumberOfSide(guicontext->hxcfe, fp)) return err(400, "side out of range");
	if(!get_side(fp, (int)t, (int)s)) return err(400, "no such track/side in this image");
	*track = (int)t;
	*side = (int)s;
	return r;
}

///////////////////////////////////////////////////////////////////////////////
// View state
///////////////////////////////////////////////////////////////////////////////

// Main thread
static std::string view_json_main()
{
	floppy_infos_window * w = viewer();
	JObj o;
	if(!w) return o.str();

	int track = (int)w->track_number_slide->value();
	int side = (int)w->side_number_slide->value();
	int mode = w->view_mode->value();
	double x_us = slider_to_us(w->x_time->value());
	double x_off = w->x_offset->value();

	std::vector<std::string> names = mode_names();
	JArr modes;
	for(size_t i = 0; i < names.size(); i++) modes.s(names[i]);

	JObj m;
	m.i("index", mode).s("name", (mode >= 0 && mode < (int)names.size()) ? names[mode] : "");

	JObj an;
	for(int i = 0; i < NB_ANALYZERS; i++)
		an.b(analyzers[i].name, (w->*(analyzers[i].button))->value() != 0);

	JObj size;
	size.i("width", guicontext->td ? hxcfe_td_getframebuffer_xres(guicontext->td) : w->floppy_map_disp->w());
	size.i("height", guicontext->td ? hxcfe_td_getframebuffer_yres(guicontext->td) : w->floppy_map_disp->h());

	o.i("track", track).i("side", side).raw("mode", m.str()).raw("modes", modes.str())
	 .n("x_time_us", x_us).n("x_offset_pct", x_off).n("y_time_us", w->y_time->value())
	 .raw("analyzers", an.str()).b("shown", w->window->shown() != 0).raw("size", size.str());

	HXCFE_SIDE * s = get_side((HXCFE_FLOPPY *)guicontext->loadedfloppy, track, side);
	if(s && mode <= 2)
	{
		double dur = track_duration_us(s);
		double start = dur * x_off / 100.0;
		JObj win;
		win.n("start_us", start).n("end_us", start + x_us);
		o.raw("window", win.str()).n("track_duration_us", dur);
	}
	return o.str();
}

static std::string view_json()
{
	std::string s;
	on_main([&]{ s = view_json_main(); });
	return s;
}

static Reply wrap_view(const std::string & view, bool rendered)
{
	// view is a JSON object: splice "ok" and "rendered" in
	std::string body = view.substr(0, view.size() - 1);
	if(body.size() > 1) body += ",";
	body += "\"rendered\":" + jbool(rendered) + ",\"ok\":true}";
	Reply r;
	r.status = 200;
	r.body = body;
	return r;
}

///////////////////////////////////////////////////////////////////////////////
// Route handlers
///////////////////////////////////////////////////////////////////////////////

static std::string loaded_json()
{
	HXCFE_FLOPPY * fp = (HXCFE_FLOPPY *)guicontext->loadedfloppy;
	if(!fp || guicontext->loading) return "null";

	JObj o;
	pthread_mutex_lock(&g_state_lock);
	bool ours = (fp == g_opened_fp);
	std::string path = g_opened_path, loader = g_opened_loader;
	pthread_mutex_unlock(&g_state_lock);

	if(ours) o.s("path", path).s("name", base_of(path)).s("loader", loader);
	else o.null("path").s("name", guicontext->bufferfilename).null("loader");

	o.i("tracks", hxcfe_getNumberOfTrack(guicontext->hxcfe, fp))
	 .i("sides", hxcfe_getNumberOfSide(guicontext->hxcfe, fp))
	 .s("interface_mode", hxcfe_getFloppyInterfaceModeName(guicontext->hxcfe, hxcfe_floppyGetInterfaceMode(guicontext->hxcfe, fp)) ?: "");
	return o.str();
}

static const char * route_list[] =
{
	"GET /status", "POST /open", "GET /view", "POST /view", "POST /zoom", "GET /track",
	"GET /summary", "GET /histogram", "POST /screenshot", "GET /fs/list", "POST /fs/extract", "POST /quit",
};

static Reply h_status(const Params &)
{
	JArr routes;
	for(size_t i = 0; i < sizeof(route_list)/sizeof(route_list[0]); i++) routes.s(route_list[i]);
	JObj o;
	o.s("app", "HxCFloppyEmulator").s("version", STR_FILE_VERSION2).i("api", CONTROL_API_VERSION)
	 .i("pid", getpid()).raw("routes", routes.str())
	 .b("loading", guicontext->loading != 0).raw("loaded", loaded_json());
	return ok(o);
}

static Reply h_open(const Params & p)
{
	Params::const_iterator it = p.find("path");
	if(it == p.end() || it->second.empty()) return err(400, "missing path");
	std::string path = it->second;
	if(path[0] != '/') return err(400, "path must be absolute");
	struct stat st;
	if(stat(path.c_str(), &st) != 0) return err(404, "no such file: " + path);
	if(!S_ISREG(st.st_mode)) return err(400, "not a regular file: " + path);
	if(access(path.c_str(), R_OK) != 0) return err(403, "cannot read: " + path);
	if(guicontext->loading) return err(409, "an image is already loading");

	// Show the analyzer so the GUI re-renders the new image.
	on_main([&]{ if(viewer()) viewer()->window->show(); });

	guicontext->loading = 1;

	HXCFE_IMGLDR * ldr = hxcfe_imgInitLoader(guicontext->hxcfe);
	if(!ldr) { guicontext->loading = 0; return err(500, "cannot create an image loader"); }

	guicontext->loadingprogess = 0;
	hxcfe_imgSetProgressCallback(ldr, progress_callback, (void*)guicontext);

	int loaderid = hxcfe_imgAutoSetectLoader(ldr, (char*)path.c_str(), 0);
	if(loaderid < 0)
	{
		hxcfe_imgDeInitLoader(ldr);
		guicontext->loading = 0;
		return err(422, "no loader recognises this file");
	}

	int ret = HXCFE_NOERROR;
	double t_load = now_ms();
	HXCFE_FLOPPY * fp = hxcfe_imgLoad(ldr, (char*)path.c_str(), loaderid, &ret);
	clog("open: libhxcfe load took %.0f ms", now_ms() - t_load);
	if(ret != HXCFE_NOERROR || !fp)
	{
		if(fp) hxcfe_imgUnload(ldr, fp);
		hxcfe_imgDeInitLoader(ldr);
		guicontext->loading = 0;
		char tmp[64];
		snprintf(tmp, sizeof(tmp), "load failed (libhxcfe error %d)", ret);
		return err(422, tmp);
	}

	std::string loadername = hxcfe_imgGetLoaderName(ldr, loaderid) ?: "";

	// Swap it in on the main thread, between renders, exactly where the GUI's
	// own loader puts it. The previous image is only dropped after success.
	unsigned int c0 = 0;
	bool swapped = false;
	while(!swapped)
	{
		on_main([&]{
			hxc_entercriticalsection(guicontext->hxcfe, 1);
			if(!guicontext->updating)
			{
				HXCFE_FLOPPY * old = (HXCFE_FLOPPY *)guicontext->loadedfloppy;
				guicontext->loadedfloppy = fp;
				guicontext->loadstatus = ret;
				hxc_getfilenamebase((char*)path.c_str(), guicontext->bufferfilename, SYS_PATH_TYPE);
				if(old && !g_fs_wedged) hxcfe_imgUnload(ldr, old);   // a stuck FS reader may still use it
				c0 = guicontext->render_count;
				guicontext->updatefloppyinfos++;
				guicontext->updatefloppyfs++;
				swapped = true;
			}
			hxc_leavecriticalsection(guicontext->hxcfe, 1);
		});
		if(!swapped) { hxc_setevent(guicontext->hxcfe, 10); usleep(20000); }   // kick a stuck render thread
	}

	pthread_mutex_lock(&g_state_lock);
	g_opened_fp = fp;
	g_opened_path = path;
	g_opened_loader = loadername;
	pthread_mutex_unlock(&g_state_lock);

	hxcfe_imgDeInitLoader(ldr);
	guicontext->loading = 0;

	bool rendered = wait_render(c0 + 1);

	JObj o;
	o.raw("loaded", loaded_json()).b("rendered", rendered);
	return ok(o);
}

static Reply h_view_get(const Params &)
{
	return wrap_view(view_json(), true);
}

static Reply h_view_set(const Params & p)
{
	HXCFE_FLOPPY * fp = (HXCFE_FLOPPY *)guicontext->loadedfloppy;
	long track = -1, side = -1;
	int mode = -1;
	double x_us = -1, x_off = -1, y_us = -1;
	bool want_analyzers = false;
	bool an_flags[NB_ANALYZERS];

	// Validate everything first; change nothing on a bad request.
	if(has(p, "track"))
	{
		if(!get_int(p, "track", &track)) return err(400, "track must be an integer");
		int nt = fp ? hxcfe_getNumberOfTrack(guicontext->hxcfe, fp) : 0;
		if(track < 0 || (fp && track >= nt)) return err(400, "track out of range");
	}
	if(has(p, "side"))
	{
		if(!get_int(p, "side", &side)) return err(400, "side must be an integer");
		int ns = fp ? hxcfe_getNumberOfSide(guicontext->hxcfe, fp) : 2;
		if(side < 0 || side >= ns) return err(400, "side out of range");
	}
	if(has(p, "mode"))
	{
		mode = parse_mode(p.find("mode")->second);
		if(mode < 0) return err(400, "unknown view mode");
	}
	if(has(p, "x_time_us"))
	{
		if(!get_double(p, "x_time_us", &x_us) || x_us < X_TIME_MIN_US || x_us > X_TIME_MAX_US)
			return err(400, "x_time_us must be between 1 and 1000000");
	}
	if(has(p, "x_offset_pct"))
	{
		if(!get_double(p, "x_offset_pct", &x_off) || x_off < 0 || x_off > 100)
			return err(400, "x_offset_pct must be between 0 and 100");
	}
	if(has(p, "y_time_us"))
	{
		if(!get_double(p, "y_time_us", &y_us) || y_us < 2 || y_us > 64)
			return err(400, "y_time_us must be between 2 and 64");
	}
	if(has(p, "analyzers"))
	{
		want_analyzers = true;
		for(int i = 0; i < NB_ANALYZERS; i++) an_flags[i] = false;
		std::string list = p.find("analyzers")->second;
		size_t i = 0;
		while(i <= list.size())
		{
			size_t j = list.find(',', i);
			if(j == std::string::npos) j = list.size();
			std::string name = list.substr(i, j - i);
			if(!name.empty())
			{
				int k;
				for(k = 0; k < NB_ANALYZERS; k++) if(name == analyzers[k].name) break;
				if(k == NB_ANALYZERS) return err(400, "unknown analyzer: " + name);
				an_flags[k] = true;
			}
			i = j + 1;
		}
	}
	bool show = get_bool(p, "show", false);

	bool rendered = true;

	// Phase 1: mode, track, side, analyzers. A mode change makes the render
	// thread restore that mode's saved offset, so offsets go in phase 2.
	bool phase1 = (mode >= 0 || track >= 0 || side >= 0 || want_analyzers || show);
	if(phase1)
	{
		unsigned int target = 0;
		on_main([&]{
			floppy_infos_window * w = viewer();
			if(show) w->window->show();
			if(mode >= 0) w->view_mode->value(mode);
			if(track >= 0) w->track_number_slide->value((double)track);
			if(side >= 0) w->side_number_slide->value((double)side);
			if(want_analyzers)
				for(int i = 0; i < NB_ANALYZERS; i++) (w->*(analyzers[i].button))->value(an_flags[i] ? 1 : 0);
			target = trigger_render_main();
		});
		rendered = wait_render(target) && rendered;
	}

	if(x_us >= 0 || x_off >= 0 || y_us >= 0)
	{
		unsigned int target = 0;
		on_main([&]{
			floppy_infos_window * w = viewer();
			if(x_us >= 0) w->x_time->value(us_to_slider(x_us));
			if(x_off >= 0) w->x_offset->value(x_off);
			if(y_us >= 0) w->y_time->value(y_us);
			target = trigger_render_main();
		});
		rendered = wait_render(target) && rendered;
	}

	return wrap_view(view_json(), rendered);
}

static Reply h_zoom(const Params & p)
{
	HXCFE_FLOPPY * fp;
	Reply r = need_floppy(&fp);
	if(r.status) return r;

	if(get_bool(p, "reset", false))
	{
		unsigned int target = 0;
		on_main([&]{
			floppy_infos_window * w = viewer();
			int mode = w->view_mode->value();
			HXCFE_SIDE * s = get_side(fp, (int)w->track_number_slide->value(), (int)w->side_number_slide->value());
			w->x_offset->value(0);
			if(mode <= 2 && s)
				w->x_time->value(us_to_slider(std::min(X_TIME_MAX_US, ceil(track_duration_us(s)) + 1)));
			hxcfe_td_zoom_area(guicontext->td, 0, 0, 0, 0);
			target = trigger_render_main();
		});
		bool rendered = wait_render(target);
		JObj o;
		o.raw("view", view_json()).b("rendered", rendered);
		return ok(o);
	}

	int track = 0, side = 0;
	r = get_track_side(p, fp, &track, &side, true);
	if(r.status) return r;

	HXCFE_SIDE * s = get_side(fp, track, side);
	double dur = track_duration_us(s);
	double w_start = 0, w_len = std::min(X_TIME_MAX_US, ceil(dur) + 1);
	JObj sector_obj;
	bool have_sector = false;

	if(has(p, "sector"))
	{
		long sid;
		if(!get_int(p, "sector", &sid)) return err(400, "sector must be an integer");
		bool flags[NB_ANALYZERS];
		on_main([&]{ analyzer_flags_main(flags); });
		std::vector<SectorInfo> list = list_sectors(fp, track, side, flags);
		const SectorInfo * hit = NULL;
		for(size_t i = 0; i < list.size(); i++)
			if(list[i].id == sid) { hit = &list[i]; break; }
		if(!hit) return err(404, "sector not found on this track");

		double len = hit->end_us - hit->start_us;
		double margin = len * 0.25;
		w_start = std::max(0.0, hit->start_us - margin);
		w_len = std::max(X_TIME_MIN_US, std::min(X_TIME_MAX_US, len + 2 * margin));
		sector_obj.i("id", hit->id).n("start_us", hit->start_us).n("end_us", hit->end_us).b("bad", hit->bad);
		have_sector = true;
	}

	double x_off = dur > 0 ? (w_start * 100.0 / dur) : 0;
	if(x_off > 100) x_off = 100;

	bool rendered = true;
	unsigned int target = 0;
	on_main([&]{
		floppy_infos_window * w = viewer();
		w->window->show();
		w->view_mode->value(0);
		w->track_number_slide->value(track);
		w->side_number_slide->value(side);
		target = trigger_render_main();
	});
	rendered = wait_render(target) && rendered;

	on_main([&]{
		floppy_infos_window * w = viewer();
		w->x_offset->value(x_off);
		w->x_time->value(us_to_slider(w_len));
		target = trigger_render_main();
	});
	rendered = wait_render(target) && rendered;

	JObj win;
	win.n("start_us", dur * x_off / 100.0).n("end_us", dur * x_off / 100.0 + w_len);

	JObj o;
	o.raw("view", view_json()).raw("window", win.str()).n("track_duration_us", dur).b("rendered", rendered);
	if(have_sector) o.raw("sector", sector_obj.str());
	return ok(o);
}

static Reply h_track(const Params & p)
{
	HXCFE_FLOPPY * fp;
	Reply r = need_floppy(&fp);
	if(r.status) return r;
	int track = 0, side = 0;
	r = get_track_side(p, fp, &track, &side, true);
	if(r.status) return r;

	HXCFE * h = guicontext->hxcfe;
	HXCFE_SIDE * s = get_side(fp, track, side);

	bool flags[NB_ANALYZERS];
	on_main([&]{ analyzer_flags_main(flags); });
	std::vector<SectorInfo> list = list_sectors(fp, track, side, flags);

	JArr sectors, bad;
	for(size_t i = 0; i < list.size(); i++)
	{
		sectors.raw(sector_json(list[i]));
		if(list[i].bad) bad.n(list[i].id);
	}

	int bitrate = hxcfe_getTrackBitrate(h, fp, track, side);
	bool variable = (bitrate == VARIABLEBITRATE);
	double mean = bitrate;
	if(variable && s->timingbuffer && s->tracklen > 0)
	{
		double sum = 0;
		int n = (s->tracklen + 7) / 8;
		for(int i = 0; i < n; i++) sum += s->timingbuffer[i];
		mean = n ? sum / n : 0;
	}

	JObj o;
	o.i("track", track).i("side", side)
	 .i("rpm", hxcfe_getTrackRPM(h, fp, track))
	 .raw("bitrate", variable ? std::string("null") : jint(bitrate))
	 .b("bitrate_variable", variable).n("mean_bitrate", floor(mean + 0.5))
	 .s("encoding", hxcfe_getTrackEncodingName(h, hxcfe_getTrackEncoding(h, fp, track, side)) ?: "")
	 .i("length_cells", s->tracklen).n("duration_us", track_duration_us(s))
	 .b("has_stream", s->stream_dump != NULL)
	 .raw("sectors", sectors.str()).raw("bad_sectors", bad.str());
	return ok(o);
}

static Reply h_summary(const Params &)
{
	HXCFE_FLOPPY * fp;
	Reply r = need_floppy(&fp);
	if(r.status) return r;

	bool flags[NB_ANALYZERS];
	on_main([&]{ analyzer_flags_main(flags); });

	// A private renderer: the same disk drawing the analyzer does, whose
	// sector list is what the disk view's per-side counts are made from.
	// Always "Dummy disk" (3): a physical disk type the image doesn't fit
	// (e.g. 8" for an 80-track image) draws nothing and would count 0.
	const int mode = 3;
	HXCFE_TD * td = hxcfe_td_init(guicontext->hxcfe, 1000, 500);
	if(!td) return err(500, "cannot create a renderer");
	for(int a = 0; a < NB_ANALYZERS; a++)
		for(int e = 0; e < 4 && analyzers[a].encodings[e] >= 0; e++)
			hxcfe_td_activate_analyzer(td, analyzers[a].encodings[e], flags[a] ? 1 : 0);
	hxcfe_td_select_view_type(td, mode);
	hxcfe_td_draw_disk(td, fp);

	int nsides = hxcfe_getNumberOfSide(guicontext->hxcfe, fp);
	std::vector<int> count(nsides, 0), badc(nsides, 0), bytes(nsides, 0);
	for(s_sectorlist * sl = hxcfe_td_getlastsectorlist(td); sl; sl = sl->next_element)
	{
		if(!sl->sectorconfig || sl->side < 0 || sl->side >= nsides) continue;
		count[sl->side]++;
		bytes[sl->side] += hxcfe_getSectorConfigSectorSize(guicontext->hxcfe, sl->sectorconfig);
		if(sector_is_bad(guicontext->hxcfe, sl->sectorconfig)) badc[sl->side]++;
	}
	hxcfe_td_deinit(td);

	JArr sides;
	for(int i = 0; i < nsides; i++)
	{
		JObj so;
		so.i("side", i).i("sectors", count[i]).i("bad", badc[i]).i("size_bytes", bytes[i]);
		sides.raw(so.str());
	}
	JObj o;
	o.i("tracks", hxcfe_getNumberOfTrack(guicontext->hxcfe, fp)).raw("sides", sides.str());
	return ok(o);
}

static Reply h_histogram(const Params & p)
{
	HXCFE_FLOPPY * fp;
	Reply r = need_floppy(&fp);
	if(r.status) return r;
	int track = 0, side = 0;
	r = get_track_side(p, fp, &track, &side, true);
	if(r.status) return r;

	long bin_ns = 50;
	if(has(p, "bin_ns") && (!get_int(p, "bin_ns", &bin_ns) || bin_ns < 5 || bin_ns > 1000))
		return err(400, "bin_ns must be between 5 and 1000");

	HXCFE_SIDE * s = get_side(fp, track, side);
	HXCFE_TRKSTREAM * st = s->stream_dump;
	if(!st || !st->channels[0].stream || !st->channels[0].nb_of_pulses)
		return err(409, "this track has no flux stream (not a flux image)");

	const double max_ns = 20000;
	int nbins = (int)(max_ns / bin_ns) + 1;
	std::vector<long> bins(nbins, 0);
	double tick_ns = 1e9 / (double)(st->tick_freq ? st->tick_freq : TICKFREQ);
	long over = 0;
	for(uint32_t i = 0; i < st->channels[0].nb_of_pulses; i++)
	{
		double ns = st->channels[0].stream[i] * tick_ns;
		long b = (long)(ns / bin_ns);
		if(b >= nbins) { over++; continue; }
		bins[b]++;
	}

	// Peaks: local maxima of a 3-bin smoothed histogram, at least 2% of the
	// tallest bin, then the weighted centre of the bins around each.
	long maxc = 0;
	for(int i = 0; i < nbins; i++) maxc = std::max(maxc, bins[i]);
	std::vector<double> sm(nbins, 0);
	for(int i = 0; i < nbins; i++)
		sm[i] = bins[i] + (i ? bins[i-1] : 0) + (i + 1 < nbins ? bins[i+1] : 0);
	int win = std::max(1, (int)(400 / bin_ns));
	JArr peaks;
	for(int i = 0; i < nbins; i++)
	{
		if(sm[i] < 0.02 * 3 * maxc) continue;
		bool top = true;
		for(int k = std::max(0, i - win); k <= std::min(nbins - 1, i + win) && top; k++)
			if(sm[k] > sm[i] || (sm[k] == sm[i] && k < i)) top = false;
		if(!top) continue;
		double wsum = 0, csum = 0;
		for(int k = std::max(0, i - win); k <= std::min(nbins - 1, i + win); k++)
		{
			wsum += bins[k] * ((k + 0.5) * bin_ns);
			csum += bins[k];
		}
		peaks.n(floor(wsum / csum + 0.5));
	}

	JArr out;
	for(int i = 0; i < nbins; i++)
		if(bins[i]) out.raw("[" + jint((long long)i * bin_ns) + "," + jint(bins[i]) + "]");

	JObj o;
	o.i("track", track).i("side", side).i("pulses", st->channels[0].nb_of_pulses)
	 .i("revolutions", st->nb_of_index > 1 ? st->nb_of_index - 1 : st->nb_of_index)
	 .i("bin_ns", bin_ns).i("over_range", over).raw("bins", out.str()).raw("peaks_ns", peaks.str());
	return ok(o);
}

static Reply h_screenshot(const Params & p)
{
	std::string dest;
	Reply r;
	if(!check_dest(p, "path", dest, r)) return r;
	std::string what = has(p, "what") ? p.find("what")->second : "window";
	if(what != "window" && what != "view") return err(400, "what must be window or view");
	if(!mkdirs(parent_of(dest))) return err(500, "cannot create the folder for " + dest);

	// Make sure the last change has been drawn.
	wait_render(guicontext->render_count);

	int width = 0, height = 0;
	bool written = false;
	bool done = false;
	while(!done)
	{
		on_main([&]{
			floppy_infos_window * w = viewer();
			hxc_entercriticalsection(guicontext->hxcfe, 1);
			if(guicontext->updating || !guicontext->td || !guicontext->flayoutframebuffer)
			{
				hxc_leavecriticalsection(guicontext->hxcfe, 1);
				return;
			}
			int fw = hxcfe_td_getframebuffer_xres(guicontext->td);
			int fh = hxcfe_td_getframebuffer_yres(guicontext->td);
			if(what == "view")
			{
				width = fw; height = fh;
				written = write_png(dest, (const unsigned char *)guicontext->flayoutframebuffer, fw, fh, 3, 0);
			}
			else
			{
				Fl_Window * win = w->window;
				width = win->w(); height = win->h();
				Fl_Image_Surface * surf = new Fl_Image_Surface(width, height, 0);
				Fl_Surface_Device::push_current(surf);
				fl_color(FL_BACKGROUND_COLOR);
				fl_rectf(0, 0, width, height);
				surf->draw(win, 0, 0);
				fl_draw_image((const unsigned char *)guicontext->flayoutframebuffer,
				              w->floppy_map_disp->x(), w->floppy_map_disp->y(), fw, fh, 3, 0);
				Fl_RGB_Image * img = surf->image();
				Fl_Surface_Device::pop_current();
				delete surf;
				if(img)
				{
					width = img->w(); height = img->h();
					written = write_png(dest, (const unsigned char *)img->data()[0], img->w(), img->h(), img->d(), img->ld());
					delete img;
				}
			}
			hxc_leavecriticalsection(guicontext->hxcfe, 1);
			done = true;
		});
		if(!done) { hxc_setevent(guicontext->hxcfe, 10); usleep(20000); }   // kick a stuck render thread
	}

	if(!written) return err(500, "could not write the PNG");
	JObj o;
	o.s("path", dest).s("what", what).i("width", width).i("height", height);
	return ok(o);
}

///////////////////////////////////////////////////////////////////////////////
// File system (read only)
///////////////////////////////////////////////////////////////////////////////

// The first two members of libhxcfe's HXCFE_FSMNG (fs_manager.h), to report
// which file system mounted.
struct fsmng_head { void * hxcfe; int32_t fs_selected; };

struct FsEntry { std::string path, name; bool is_dir; long size; bool unsafe; };

// A directory that was listed but not descended into, and why.
struct FsNote { std::string path, reason; };

#define FS_MAX_DEPTH   16
#define FS_MAX_ENTRIES 20000

// On-disk names come from the image and can be anything. A name is unsafe
// as a host path component if it is empty, "." or "..", or contains a path
// separator, a NUL or a control character.
static bool unsafe_fs_name(const std::string & n)
{
	if(n.empty() || n == "." || n == "..") return true;
	for(size_t i = 0; i < n.size(); i++)
	{
		unsigned char c = (unsigned char)n[i];
		if(c == '/' || c == '\\' || c < 0x20 || c == 0x7F) return true;
	}
	return false;
}

static std::string join_fs(const std::string & dir, const std::string & name)
{
	if(dir.empty() || dir == "/") return "/" + name;
	return dir + "/" + name;
}

static std::string norm_fs(const std::string & p)
{
	std::vector<std::string> parts = split_path(p);
	std::string out;
	for(size_t i = 0; i < parts.size(); i++) out += "/" + parts[i];
	return out.empty() ? "/" : out;
}

// Reads one directory. Returns false if it cannot be opened. A name seen
// twice means the reader has gone round a looping cluster chain: stop there
// and set *repeated.
static bool fs_readdir_one(HXCFE_FSMNG * fs, const std::string & dir, std::vector<FsEntry> & here, bool * repeated = NULL)
{
	int32_t dh = hxcfe_openDir(fs, (char*)dir.c_str());
	if(dh <= 0) return false;
	HXCFE_FSENTRY de;
	std::map<std::string, int> seen;
	if(repeated) *repeated = false;
	while(here.size() < FS_MAX_ENTRIES)
	{
		memset(&de, 0, sizeof(de));
		if(hxcfe_readDir(fs, dh, &de) <= 0) break;
		de.entryname[sizeof(de.entryname) - 1] = 0;
		std::string name = de.entryname;
		if(name == "." || name == "..") continue;
		if(seen[name]++) { if(repeated) *repeated = true; break; }
		FsEntry e;
		e.name = name;
		e.unsafe = unsafe_fs_name(name);
		e.path = join_fs(dir, name);
		e.is_dir = de.isdir != 0;
		e.size = e.is_dir ? 0 : de.size;
		here.push_back(e);
	}
	hxcfe_closeDir(fs, dh);
	return true;
}

// A directory's contents as a string, to spot a directory that is its own
// ancestor (a loop in a damaged or hostile image: same entries again).
static std::string fs_signature(const std::vector<FsEntry> & v)
{
	std::string sig;
	for(size_t i = 0; i < v.size(); i++)
		sig += v[i].name + "|" + (v[i].is_dir ? "d" : jint(v[i].size)) + "\n";
	return sig;
}

// Lists dir; with recursive, descends into subdirectories, but never into
// one whose name is unsafe, which repeats an ancestor, or deeper than
// FS_MAX_DEPTH. Those are listed but noted in notes. Returns false if dir
// itself cannot be opened.
static bool fs_walk(HXCFE_FSMNG * fs, const std::string & dir, bool recursive, std::vector<FsEntry> & out,
                    std::vector<FsNote> & notes, std::vector<std::string> & ancestors, int depth)
{
	std::vector<FsEntry> here;
	bool repeated = false;
	if(!fs_readdir_one(fs, dir, here, &repeated)) return false;
	if(repeated) notes.push_back(FsNote{dir, "entries repeat (a looping cluster chain?); listing cut short"});
	if(here.size() >= FS_MAX_ENTRIES) notes.push_back(FsNote{dir, "too many entries; listing cut short"});

	std::string sig = fs_signature(here);
	ancestors.push_back(sig);
	for(size_t i = 0; i < here.size(); i++)
	{
		if(out.size() >= FS_MAX_ENTRIES) { notes.push_back(FsNote{dir, "too many entries; listing cut short"}); break; }
		out.push_back(here[i]);
		if(!recursive || !here[i].is_dir) continue;
		if(here[i].unsafe) { notes.push_back(FsNote{here[i].path, "unsafe name; not descended"}); continue; }
		if(depth + 1 >= FS_MAX_DEPTH) { notes.push_back(FsNote{here[i].path, "too deep; not descended"}); continue; }

		std::vector<FsEntry> sub;
		if(!fs_readdir_one(fs, here[i].path, sub)) { notes.push_back(FsNote{here[i].path, "cannot open directory"}); continue; }
		std::string subsig = fs_signature(sub);
		bool loop = false;
		for(size_t a = 0; a < ancestors.size(); a++) if(ancestors[a] == subsig) loop = true;
		if(loop) { notes.push_back(FsNote{here[i].path, "directory loop (same contents as a parent); not descended"}); continue; }
		fs_walk(fs, here[i].path, true, out, notes, ancestors, depth + 1);
	}
	ancestors.pop_back();
	return true;
}

static bool fs_readdir(HXCFE_FSMNG * fs, const std::string & dir, bool recursive, std::vector<FsEntry> & out,
                       std::vector<FsNote> * notes_out = NULL)
{
	std::vector<FsNote> notes;
	std::vector<std::string> ancestors;
	bool okdir = fs_walk(fs, dir, recursive, out, notes, ancestors, 0);
	if(notes_out) *notes_out = notes;
	return okdir;
}

static Reply fs_mount(HXCFE_FSMNG ** out_fs, std::string * fsname)
{
	HXCFE_FLOPPY * fp;
	Reply r = need_floppy(&fp);
	if(r.status) return r;
	HXCFE_FSMNG * fs = hxcfe_initFsManager(guicontext->hxcfe);
	if(!fs) return err(500, "cannot create a file system manager");
	if(hxcfe_mountImage(fs, fp) != HXCFE_NOERROR)
	{
		hxcfe_umountImage(fs);   // frees the FDC the last mount attempt left (about 2.6 MB)
		hxcfe_deinitFsManager(fs);
		return err(422, "no file system found on this image");
	}
	int id = ((struct fsmng_head *)fs)->fs_selected;
	if(id == FS_880KB_AMIGADOS) *fsname = "AmigaDOS 880K";
	else if(id == FS_1760KB_AMIGADOS) *fsname = "AmigaDOS 1760K";
	else *fsname = "FAT12";
	*out_fs = fs;
	r.status = 0;
	return r;
}

static void fs_unmount(HXCFE_FSMNG * fs)
{
	hxcfe_umountImage(fs);
	hxcfe_deinitFsManager(fs);
}

static std::string fs_entry_json(const FsEntry & e)
{
	JObj o;
	o.s("path", e.path).s("name", e.name).b("is_dir", e.is_dir).i("size", e.size).b("unsafe_name", e.unsafe);
	return o.str();
}

///////////////////////////////////////////////////////////////////////////////
// File-system requests run on a worker thread with a time limit: a looping or
// corrupt chain can make libhxcfe's reader spin forever (upstream W31), and
// that call can't be interrupted. If it times out, file-system requests are
// refused until the app is restarted, and the image it was reading is kept
// in memory rather than freed under it.
///////////////////////////////////////////////////////////////////////////////

struct FsJob
{
	std::function<Reply()> fn;
	Reply r;
	bool done;
	int refs;
	pthread_mutex_t m;
	pthread_cond_t c;
};

static void fsjob_release(FsJob * j)
{
	pthread_mutex_lock(&j->m);
	int left = --j->refs;
	pthread_mutex_unlock(&j->m);
	if(!left)
	{
		pthread_mutex_destroy(&j->m);
		pthread_cond_destroy(&j->c);
		delete j;
	}
}

static void * fs_worker(void * p)
{
	FsJob * j = (FsJob *)p;
	Reply r = j->fn();
	pthread_mutex_lock(&j->m);
	j->r = r;
	j->done = true;
	pthread_cond_signal(&j->c);
	pthread_mutex_unlock(&j->m);
	fsjob_release(j);
	return NULL;
}

static Reply run_fs(std::function<Reply()> fn)
{
	if(g_fs_wedged)
		return err(503, "file-system reading is off: an earlier request got stuck in this image's file system; restart the app (hxc_quit)");

	// The GUI's disk browser uses the same global file-system state on the
	// main thread, but only while its window is open.
	bool browser = false;
	on_main([&]{ browser = g_mw && g_mw->fs_window && g_mw->fs_window->window->shown(); });
	if(browser) return err(409, "HxC's disk browser window is open and shares the file-system state; close it first");

	FsJob * j = new FsJob();
	j->fn = fn;
	j->done = false;
	j->refs = 2;
	pthread_mutex_init(&j->m, NULL);
	pthread_cond_init(&j->c, NULL);

	pthread_t th;
	if(pthread_create(&th, NULL, fs_worker, j) != 0)
	{
		j->refs = 1;
		fsjob_release(j);
		return err(500, "cannot start a file-system worker");
	}
	pthread_detach(th);

	struct timeval now;
	gettimeofday(&now, NULL);
	long long ns = (long long)now.tv_usec * 1000 + (long long)(g_fs_timeout_ms % 1000) * 1000000;
	struct timespec deadline;
	deadline.tv_sec = now.tv_sec + g_fs_timeout_ms / 1000 + ns / 1000000000;
	deadline.tv_nsec = ns % 1000000000;

	pthread_mutex_lock(&j->m);
	int rc = 0;
	while(!j->done && rc != ETIMEDOUT)
		rc = pthread_cond_timedwait(&j->c, &j->m, &deadline);
	bool done = j->done;
	Reply r = j->r;
	pthread_mutex_unlock(&j->m);
	fsjob_release(j);

	if(!done)
	{
		g_fs_wedged = true;
		clog("file-system request timed out after %d ms; file-system requests are now refused", g_fs_timeout_ms);
		char tmp[200];
		snprintf(tmp, sizeof(tmp), "the image's file system did not answer within %d s (a looping or corrupt chain?); "
		         "file-system requests are off until the app is restarted", g_fs_timeout_ms / 1000);
		return err(504, tmp);
	}
	return r;
}

static Reply h_fs_list_impl(const Params & p);
static Reply h_fs_extract_impl(const Params & p);

static Reply h_fs_list(const Params & p)
{
	Params copy = p;
	return run_fs([copy]{ return h_fs_list_impl(copy); });
}

static Reply h_fs_extract(const Params & p)
{
	Params copy = p;
	return run_fs([copy]{ return h_fs_extract_impl(copy); });
}

static Reply h_fs_list_impl(const Params & p)
{
	std::string dir = norm_fs(has(p, "path") ? p.find("path")->second : "/");
	bool recursive = get_bool(p, "recursive", false);
	HXCFE_FSMNG * fs;
	std::string fsname;
	Reply r = fs_mount(&fs, &fsname);
	if(r.status) return r;

	std::vector<FsEntry> list;
	std::vector<FsNote> notes;
	bool okdir = fs_readdir(fs, dir, recursive, list, &notes);
	long total = hxcfe_getTotalFsSpace(fs);
	long freeb = hxcfe_getFreeFsSpace(fs);
	fs_unmount(fs);
	if(!okdir) return err(404, "no such directory in the image: " + dir);

	JArr entries, jnotes;
	for(size_t i = 0; i < list.size(); i++) entries.raw(fs_entry_json(list[i]));
	for(size_t i = 0; i < notes.size(); i++) { JObj n; n.s("path", notes[i].path).s("reason", notes[i].reason); jnotes.raw(n.str()); }
	JObj o;
	o.s("fs", fsname).s("path", dir).i("total_bytes", total).i("free_bytes", freeb).raw("entries", entries.str())
	 .b("truncated", !notes.empty()).raw("notes", jnotes.str());
	return ok(o);
}

// Looks a path up in its parent directory listing.
static bool fs_stat(HXCFE_FSMNG * fs, const std::string & path, FsEntry & e)
{
	if(path == "/") { e.path = "/"; e.name = ""; e.is_dir = true; e.size = 0; return true; }
	std::vector<FsEntry> list;
	if(!fs_readdir(fs, parent_of(path), false, list)) return false;
	std::string name = base_of(path);
	for(size_t i = 0; i < list.size(); i++)
	{
		if(strcasecmp(list[i].name.c_str(), name.c_str()) == 0) { e = list[i]; return true; }
	}
	return false;
}

static bool extract_file(HXCFE_FSMNG * fs, const FsEntry & e, const std::string & dest, std::string & error)
{
	if(path_exists(dest)) { error = "already exists: " + dest; return false; }
	if(!mkdirs(parent_of(dest))) { error = "cannot create folder for " + dest; return false; }

	int32_t fh = hxcfe_openFile(fs, (char*)e.path.c_str());
	if(fh < 0) { error = "cannot open in image: " + e.path; return false; }
	std::vector<uint8_t> buf(e.size > 0 ? e.size : 1);
	int32_t n = e.size > 0 ? hxcfe_readFile(fs, fh, buf.data(), (int32_t)e.size) : 0;
	hxcfe_closeFile(fs, fh);
	if(n != e.size) { error = "read failed (bad sectors?): " + e.path; return false; }

	int fd = open(dest.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
	if(fd < 0) { error = "cannot create " + dest; return false; }
	size_t off = 0;
	while(off < (size_t)n)
	{
		ssize_t w = write(fd, buf.data() + off, n - off);
		if(w <= 0) { close(fd); unlink(dest.c_str()); error = "write failed: " + dest; return false; }
		off += w;
	}
	close(fd);
	return true;
}

static Reply h_fs_extract_impl(const Params & p)
{
	if(!has(p, "path") || p.find("path")->second.empty()) return err(400, "missing path");
	std::string src = norm_fs(p.find("path")->second);
	std::string dest;
	Reply r;
	if(!check_dest(p, "dest", dest, r)) return r;

	HXCFE_FSMNG * fs;
	std::string fsname;
	r = fs_mount(&fs, &fsname);
	if(r.status) return r;

	FsEntry top;
	if(!fs_stat(fs, src, top)) { fs_unmount(fs); return err(404, "no such file or directory in the image: " + src); }

	JArr files, skipped;
	bool complete = true;
	std::string error;

	if(!top.is_dir)
	{
		// One file, asked for by name: a failure is the request's error.
		bool good = extract_file(fs, top, dest, error);
		fs_unmount(fs);
		if(!good) return err(500, error);
		JObj f;
		f.s("path", top.path).s("dest", dest).i("size", top.size);
		files.raw(f.str());
	}
	else
	{
		// A folder: extract what can be extracted, and report the rest per
		// entry. Every target must stay inside dest, whatever the image's
		// names say.
		std::vector<FsEntry> list;
		std::vector<FsNote> notes;
		fs_readdir(fs, top.path, true, list, &notes);
		if(!mkdirs(dest)) { fs_unmount(fs); return err(500, "cannot create " + dest); }
		std::string root = canonical(dest);

		for(size_t i = 0; i < notes.size(); i++)
		{
			JObj sk; sk.s("path", notes[i].path).s("reason", notes[i].reason); skipped.raw(sk.str());
			complete = false;
		}

		for(size_t i = 0; i < list.size(); i++)
		{
			const FsEntry & e = list[i];
			std::string rel = e.path.substr(top.path == "/" ? 0 : top.path.size());
			std::string reason;

			// any unsafe component on the way down makes the entry unsafe
			std::string comp;
			bool bad_component = e.unsafe;
			for(size_t k = 1; k <= rel.size() && !bad_component; k++)
			{
				if(k == rel.size() || rel[k] == '/') { if(unsafe_fs_name(comp)) bad_component = true; comp.clear(); }
				else comp += rel[k];
			}

			std::string d = dest + rel;
			std::string cd = canonical(d);
			if(bad_component) reason = "unsafe name in the image; not extracted";
			else if(cd.size() <= root.size() || cd.compare(0, root.size(), root) != 0 || cd[root.size()] != '/')
				reason = "would land outside dest; not extracted";
			else if(is_protected(cd)) reason = "inside a protected folder; not extracted";
			else if(e.is_dir)
			{
				if(!mkdirs(cd)) reason = "cannot create folder " + cd;
			}
			else if(!extract_file(fs, e, cd, error)) reason = error;
			else
			{
				JObj f;
				f.s("path", e.path).s("dest", cd).i("size", e.size);
				files.raw(f.str());
			}

			if(!reason.empty())
			{
				JObj sk; sk.s("path", e.path).s("reason", reason); skipped.raw(sk.str());
				complete = false;
			}
		}
		fs_unmount(fs);
	}

	JObj o;
	o.raw("files", files.str()).raw("skipped", skipped.str()).b("complete", complete);
	return ok(o);
}

///////////////////////////////////////////////////////////////////////////////
// Quit
///////////////////////////////////////////////////////////////////////////////

static void quit_cb(void *)
{
	guicontext->exit = 1;
	if(!g_readyfile.empty()) unlink(g_readyfile.c_str());
	Fl_Window * w;
	while((w = Fl::first_window()))
		w->hide();
}

static Reply h_quit(const Params &)
{
	JObj o;
	o.b("quitting", true);
	return ok(o);
}

///////////////////////////////////////////////////////////////////////////////
// HTTP
///////////////////////////////////////////////////////////////////////////////

struct Route
{
	const char * method;
	const char * path;
	Reply (*fn)(const Params &);
};

static const Route routes[] =
{
	{ "GET",  "/status",     h_status },
	{ "POST", "/open",       h_open },
	{ "GET",  "/view",       h_view_get },
	{ "POST", "/view",       h_view_set },
	{ "POST", "/zoom",       h_zoom },
	{ "GET",  "/track",      h_track },
	{ "GET",  "/summary",    h_summary },
	{ "GET",  "/histogram",  h_histogram },
	{ "POST", "/screenshot", h_screenshot },
	{ "GET",  "/fs/list",    h_fs_list },
	{ "POST", "/fs/extract", h_fs_extract },
	{ "POST", "/quit",       h_quit },
};

static int hexval(char c)
{
	if(c >= '0' && c <= '9') return c - '0';
	if(c >= 'a' && c <= 'f') return c - 'a' + 10;
	if(c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static std::string url_decode(const std::string & s)
{
	std::string out;
	for(size_t i = 0; i < s.size(); i++)
	{
		if(s[i] == '+') out += ' ';
		else if(s[i] == '%' && i + 2 < s.size() && hexval(s[i+1]) >= 0 && hexval(s[i+2]) >= 0)
		{
			out += (char)(hexval(s[i+1]) * 16 + hexval(s[i+2]));
			i += 2;
		}
		else out += s[i];
	}
	return out;
}

static Params parse_query(const std::string & q)
{
	Params p;
	size_t i = 0;
	while(i < q.size())
	{
		size_t j = q.find('&', i);
		if(j == std::string::npos) j = q.size();
		std::string kv = q.substr(i, j - i);
		size_t e = kv.find('=');
		if(!kv.empty())
		{
			if(e == std::string::npos) p[url_decode(kv)] = "";
			else p[url_decode(kv.substr(0, e))] = url_decode(kv.substr(e + 1));
		}
		i = j + 1;
	}
	return p;
}

static bool token_ok(const std::string & given)
{
	if(given.size() != g_token.size()) return false;
	unsigned char diff = 0;
	for(size_t i = 0; i < given.size(); i++) diff |= (unsigned char)(given[i] ^ g_token[i]);
	return diff == 0;
}

static const char * status_text(int s)
{
	switch(s)
	{
		case 200: return "OK";
		case 400: return "Bad Request";
		case 401: return "Unauthorized";
		case 403: return "Forbidden";
		case 404: return "Not Found";
		case 405: return "Method Not Allowed";
		case 409: return "Conflict";
		case 413: return "Payload Too Large";
		case 422: return "Unprocessable Entity";
		case 504: return "Gateway Timeout";
		default:  return "Internal Server Error";
	}
}

static void send_all(int fd, const std::string & s)
{
	size_t off = 0;
	while(off < s.size())
	{
		ssize_t n = send(fd, s.data() + off, s.size() - off, 0);
		if(n <= 0) return;
		off += n;
	}
}

static void send_reply(int fd, const Reply & r)
{
	char hdr[256];
	snprintf(hdr, sizeof(hdr),
		"HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: %zu\r\n"
		"Cache-Control: no-store\r\nConnection: close\r\n\r\n",
		r.status, status_text(r.status), r.body.size());
	send_all(fd, std::string(hdr) + r.body);
}

// Reads one request. Returns false on a broken or oversized request.
static bool read_request(int fd, std::string & method, std::string & target, std::map<std::string, std::string> & headers)
{
	std::string buf;
	char tmp[4096];
	size_t hdr_end;
	while((hdr_end = buf.find("\r\n\r\n")) == std::string::npos)
	{
		if(buf.size() > MAX_HEADER_SIZE) return false;
		ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
		if(n <= 0) return false;
		buf.append(tmp, n);
	}

	std::string head = buf.substr(0, hdr_end);
	size_t line_end = head.find("\r\n");
	std::string reqline = head.substr(0, line_end);
	size_t sp1 = reqline.find(' ');
	size_t sp2 = reqline.find(' ', sp1 + 1);
	if(sp1 == std::string::npos || sp2 == std::string::npos) return false;
	method = reqline.substr(0, sp1);
	target = reqline.substr(sp1 + 1, sp2 - sp1 - 1);

	size_t pos = (line_end == std::string::npos) ? head.size() : line_end + 2;
	while(pos < head.size())
	{
		size_t e = head.find("\r\n", pos);
		if(e == std::string::npos) e = head.size();
		std::string line = head.substr(pos, e - pos);
		size_t c = line.find(':');
		if(c != std::string::npos)
		{
			std::string k = line.substr(0, c);
			std::transform(k.begin(), k.end(), k.begin(), ::tolower);
			size_t v = c + 1;
			while(v < line.size() && (line[v] == ' ' || line[v] == '\t')) v++;
			headers[k] = line.substr(v);
		}
		pos = e + 2;
	}

	// Drain (and ignore) any body: parameters come in the query string.
	long clen = 0;
	if(headers.count("content-length")) clen = atol(headers["content-length"].c_str());
	if(clen < 0 || clen > MAX_BODY_SIZE) return false;
	long have = (long)(buf.size() - (hdr_end + 4));
	while(have < clen)
	{
		ssize_t n = recv(fd, tmp, std::min((long)sizeof(tmp), clen - have), 0);
		if(n <= 0) return false;
		have += n;
	}
	return true;
}

static void handle_connection(int fd)
{
	std::string method, target;
	std::map<std::string, std::string> headers;
	if(!read_request(fd, method, target, headers))
	{
		send_reply(fd, err(400, "malformed request"));
		return;
	}

	if(!headers.count("x-hxc-token") || !token_ok(headers["x-hxc-token"]))
	{
		send_reply(fd, err(401, "missing or wrong X-HxC-Token"));
		return;
	}

	size_t q = target.find('?');
	std::string path = target.substr(0, q);
	Params params = (q == std::string::npos) ? Params() : parse_query(target.substr(q + 1));

	const Route * match = NULL;
	bool path_known = false;
	for(size_t i = 0; i < sizeof(routes)/sizeof(routes[0]); i++)
	{
		if(path == routes[i].path)
		{
			path_known = true;
			if(method == routes[i].method) { match = &routes[i]; break; }
		}
	}

	if(!match)
	{
		if(path_known) send_reply(fd, err(405, "method not allowed for " + path));
		else send_reply(fd, err(404, "unknown route: " + path));
		return;
	}

	double t0 = now_ms();
	clog("%s %s ...", method.c_str(), target.c_str());
	Reply r = match->fn(params);
	send_reply(fd, r);
	clog("%s %s -> %d in %.0f ms", method.c_str(), path.c_str(), r.status, now_ms() - t0);

	if(match->fn == h_quit)
	{
		shutdown(fd, SHUT_RDWR);
		Fl::awake(quit_cb, NULL);
	}
}

static void * server_thread(void *)
{
	while(!guicontext->exit)
	{
		struct sockaddr_in peer;
		socklen_t plen = sizeof(peer);
		int fd = accept(g_listen_fd, (struct sockaddr *)&peer, &plen);
		if(fd < 0)
		{
			if(errno == EINTR) continue;
			usleep(100000);
			continue;
		}
		int one = 1;
#ifdef SO_NOSIGPIPE
		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
		struct timeval tv;
		tv.tv_sec = 30; tv.tv_usec = 0;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

		if(peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK))
			handle_connection(fd);

		close(fd);
	}
	return NULL;
}

static bool write_readyfile(int port)
{
	if(g_readyfile.empty()) return true;
	JObj o;
	o.s("host", "127.0.0.1").i("port", port).i("pid", getpid()).i("api", CONTROL_API_VERSION);
	std::string tmp = g_readyfile + ".tmp";
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if(fd < 0) return false;
	std::string s = o.str() + "\n";
	bool good = write(fd, s.data(), s.size()) == (ssize_t)s.size();
	close(fd);
	if(!good) return false;
	return rename(tmp.c_str(), g_readyfile.c_str()) == 0;
}

int control_server_start(void * main_window)
{
	const char * port_s = getenv("HXC_CONTROL_PORT");
	const char * token = getenv("HXC_CONTROL_TOKEN");
	if(!port_s || !token) return 0;   // not requested: behave exactly like upstream

	if(strlen(token) < 16)
	{
		fprintf(stderr, "HxC control: HXC_CONTROL_TOKEN must be at least 16 characters; not starting\n");
		return -1;
	}

	g_mw = (Main_Window *)main_window;
	g_token = token;
	if(getenv("HXC_CONTROL_READYFILE")) g_readyfile = getenv("HXC_CONTROL_READYFILE");
	if(getenv("HXC_CONTROL_FS_TIMEOUT_MS") && atoi(getenv("HXC_CONTROL_FS_TIMEOUT_MS")) > 0)
		g_fs_timeout_ms = atoi(getenv("HXC_CONTROL_FS_TIMEOUT_MS"));

	if(getenv("HXC_CONTROL_PROTECT"))
	{
		std::string list = getenv("HXC_CONTROL_PROTECT");
		size_t i = 0;
		while(i <= list.size())
		{
			size_t j = list.find(':', i);
			if(j == std::string::npos) j = list.size();
			std::string d = list.substr(i, j - i);
			if(!d.empty() && d[0] == '/') g_protected.push_back(canonical(d));
			i = j + 1;
		}
	}

	int port = atoi(port_s);
	if(port < 0 || port > 65535) return -1;

	g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if(g_listen_fd < 0) return -1;
	int one = 1;
	setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	fcntl(g_listen_fd, F_SETFD, FD_CLOEXEC);

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // loopback only
	if(bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(g_listen_fd, 8) != 0)
	{
		fprintf(stderr, "HxC control: cannot listen on 127.0.0.1:%d (%s)\n", port, strerror(errno));
		close(g_listen_fd);
		g_listen_fd = -1;
		return -1;
	}

	socklen_t alen = sizeof(addr);
	getsockname(g_listen_fd, (struct sockaddr *)&addr, &alen);
	int actual = ntohs(addr.sin_port);

	pthread_t th;
	if(pthread_create(&th, NULL, server_thread, NULL) != 0)
	{
		close(g_listen_fd);
		g_listen_fd = -1;
		return -1;
	}
	pthread_detach(th);

	write_readyfile(actual);
	clog("listening on 127.0.0.1:%d", actual);
	return 0;
}
