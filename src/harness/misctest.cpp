/*
 * Headless behavioural tests for src/shims/misc_linux.cpp -- the Linux POSIX
 * shims for the Win32 file helpers the dsp modules call (PathFileExistsW,
 * _mkdir, _sfxOpenWin32File, _sfxGet/SetFileTime, _sfxCloseHandle,
 * _sfxFillStatWide, fileWin32CreateFile_Wide and the UTF-8 <-> UTF-16
 * MultiByteToWideChar / WideCharToMultiByte converters).
 *
 * Every exported function here is testable headless: the shim only touches
 * the local filesystem (stat / fopen / utimensat) and pure string
 * conversions -- nothing spawns processes or talks to Pulse/PipeWire, so no
 * function is skipped.  The shim is compiled separately and linked as
 * $(OBJDIR)/src/shims/misc_linux.o (see src/Makefile), so the tests
 * exercise the exact object that ships in libdfxdsp_linux.a, including its
 * extern "C" surface.
 *
 * Bounded runtime: all cases are pure filesystem/conversion checks in a
 * mkdtemp directory; there are no sleeps at all.
 */

#include <clocale>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <windows.h>


/* fileWin32CreateFile_Wide is a mangled C++ function (not extern "C");
 * its parameter types are what matter for mangling, so a forward
 * declaration of CSlout is enough to call it. */
class CSlout;
void *fileWin32CreateFile_Wide(const wchar_t *, unsigned long, unsigned long,
			       void *, unsigned long, unsigned long, void *, CSlout *);

/* _mkdir is not declared in any shim header. */
extern "C" int _mkdir(const char *);

/* Declarations for the shim's exported symbols (linked from
 * $(OBJDIR)/src/shims/misc_linux.o; see src/Makefile). */
extern "C" int PathFileExistsW(const wchar_t *);
extern "C" int _mkdir(const char *);
extern "C" void *_sfxOpenWin32File(const wchar_t *path, unsigned long access,
                                   unsigned long disposition, unsigned long flags);
extern "C" int _sfxGetFileTime(void *handle, void *created, void *accessed,
                               void *modified);
extern "C" int _sfxSetFileTime(void *handle, const void *created,
                               const void *accessed, const void *modified);
extern "C" int _sfxCloseHandle(void *handle);
extern "C" int CloseHandle(void *handle);
extern "C" int GetFileTime(void *handle, void *created, void *accessed,
                           void *modified);
extern "C" int SetFileTime(void *handle, const void *created,
                           const void *accessed, const void *modified);
extern "C" int _sfxFillStatWide(const wchar_t *wcp_path, unsigned long *mode,
                                long long *size, time_t *mtime);
extern "C" int MultiByteToWideChar(unsigned int codepage, unsigned long flags,
                                   const char *src, int src_len, wchar_t *dst,
                                   int dst_chars);
extern "C" int WideCharToMultiByte(unsigned int codepage, unsigned long flags,
                                   const wchar_t *src, int src_len, char *dst,
                                   int dst_bytes, const char *default_char,
                                   int *used_default);

[[noreturn]] static void fail(const char *file, int line,
			      const std::string &what, const std::string &seen)
{
	std::fprintf(stderr, "FAIL %s:%d: %s (seen: %s)\n",
		     file, line, what.c_str(), seen.c_str());
	std::exit(1);
}

static void check(bool ok, const std::string &what, const std::string &seen,
		  const char *file, int line)
{
	if (!ok)
		fail(file, line, what, seen);
}

#define CHECK(cond, what, seen) check((cond), (what), (seen), __FILE__, __LINE__)

#ifdef DEBUG_TRACE
static void section(const char *name)
{
	std::fprintf(stderr, "misctest: %s\n", name);
}
#else
static void section(const char *) {}
#endif

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static std::wstring widen(const std::string &s)
{
	return std::wstring(s.begin(), s.end());
}

static void write_file(const std::string &path, const char *contents)
{
	FILE *fp = std::fopen(path.c_str(), "wb");
	if (!fp)
		fail(__FILE__, __LINE__, "setup: fopen for write failed", path);
	std::fwrite(contents, 1, std::strlen(contents), fp);
	std::fclose(fp);
}

static std::string slurp(const std::string &path)
{
	FILE *fp = std::fopen(path.c_str(), "rb");
	if (!fp)
		fail(__FILE__, __LINE__, "setup: fopen for read failed", path);
	std::string out;
	char buf[256];
	size_t n;
	while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0)
		out.append(buf, n);
	std::fclose(fp);
	return out;
}

static void set_mtime(const std::string &path, long sec, long nsec)
{
	struct timespec ts[2] = {{sec, nsec}, {sec, nsec}};
	if (utimensat(AT_FDCWD, path.c_str(), ts, 0) != 0)
		fail(__FILE__, __LINE__, "setup: utimensat failed", path);
}

static void read_mtime(const std::string &path, long &sec, long &nsec)
{
	struct stat st;
	if (stat(path.c_str(), &st) != 0)
		fail(__FILE__, __LINE__, "setup: stat failed", path);
	sec = st.st_mtim.tv_sec;
	nsec = st.st_mtim.tv_nsec;
}

static FILETIME make_filetime(unsigned long long unix_sec)
{
	unsigned long long ticks = (unix_sec + 11644473600ULL) * 10000000ULL;
	FILETIME ft;
	ft.dwLowDateTime = (unsigned long)(ticks & 0xFFFFFFFFULL);
	ft.dwHighDateTime = (unsigned long)(ticks >> 32);
	return ft;
}

static unsigned long long filetime_ticks(const FILETIME &ft)
{
	return ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

/* ------------------------------------------------------------------ */
/* 1. PathFileExistsW                                                  */
/* ------------------------------------------------------------------ */

static void test_path_file_exists(const std::string &dir)
{
	section("PathFileExistsW");

	const std::string existing = dir + "/exists.txt";
	write_file(existing, "x");

	CHECK(PathFileExistsW(NULL) == 0, "NULL path returns 0", "nonzero");
	CHECK(PathFileExistsW(widen(existing).c_str()) != 0,
	      "existing file reports present", "0");
	CHECK(PathFileExistsW(widen(dir + "/missing.txt").c_str()) == 0,
	      "nonexistent file reports absent", "nonzero");

	/* A wide path with a character the C locale cannot convert makes
	 * wcstombs fail, which the shim maps to "does not exist". */
	std::wstring bad = widen(dir + "/");
	bad += L'\u00e9';
	CHECK(PathFileExistsW(bad.c_str()) == 0,
	      "unconvertible wide path returns 0", "nonzero");

	/* A path longer than the 1024-byte conversion buffer cannot be
	 * converted, so it is reported absent rather than truncated. */
	std::wstring long_path = widen(dir + "/");
	long_path += std::wstring(2000, L'a');
	CHECK(PathFileExistsW(long_path.c_str()) == 0,
	      "path longer than conversion buffer returns 0", "nonzero");
}

/* ------------------------------------------------------------------ */
/* 2. _mkdir                                                           */
/* ------------------------------------------------------------------ */

static void test_mkdir(const std::string &dir)
{
	section("_mkdir");

	const std::string sub = dir + "/newdir";
	CHECK(_mkdir(sub.c_str()) == 0, "mkdir of fresh directory succeeds",
	      "nonzero");
	struct stat st;
	CHECK(stat(sub.c_str(), &st) == 0 && S_ISDIR(st.st_mode),
	      "directory was created", "not a directory");

	errno = 0;
	CHECK(_mkdir(sub.c_str()) == -1 && errno == EEXIST,
	      "re-creating an existing directory fails with EEXIST",
	      "returned != -1 or errno != EEXIST");

	errno = 0;
	CHECK(_mkdir((dir + "/no/parent/dir").c_str()) == -1 &&
	      errno == ENOENT,
	      "mkdir under a missing parent fails with ENOENT",
	      "returned != -1 or errno != ENOENT");
}

/* ------------------------------------------------------------------ */
/* 3. _sfxOpenWin32File / _sfxCloseHandle / CloseHandle                */
/* ------------------------------------------------------------------ */

static void test_open_close(const std::string &dir)
{
	section("_sfxOpenWin32File");

	const std::string existing = dir + "/open.txt";
	write_file(existing, "hello");
	const std::string missing = dir + "/missing.txt";

	CHECK(_sfxOpenWin32File(NULL, GENERIC_READ, OPEN_EXISTING, 0)
	      == INVALID_HANDLE_VALUE,
	      "NULL path returns INVALID_HANDLE_VALUE", "handle");

	std::wstring bad = widen(dir + "/");
	bad += L'\u00e9';
	CHECK(_sfxOpenWin32File(bad.c_str(), GENERIC_READ, OPEN_EXISTING, 0)
	      == INVALID_HANDLE_VALUE,
	      "unconvertible wide path returns INVALID_HANDLE_VALUE", "handle");

	/* Disposition guards: these must fail before fopen is attempted. */
	CHECK(_sfxOpenWin32File(widen(existing).c_str(), GENERIC_READ, CREATE_NEW, 0) == INVALID_HANDLE_VALUE,
	      "CREATE_NEW on an existing file fails", "handle");
	CHECK(_sfxOpenWin32File(widen(missing).c_str(), GENERIC_READ, OPEN_EXISTING, 0) == INVALID_HANDLE_VALUE,
	      "OPEN_EXISTING on a missing file fails", "handle");
	CHECK(_sfxOpenWin32File(widen(missing).c_str(), GENERIC_READ, TRUNCATE_EXISTING, 0) == INVALID_HANDLE_VALUE,
	      "TRUNCATE_EXISTING on a missing file fails", "handle");

	/* Read-only open of an existing file. */
	void *h = _sfxOpenWin32File(widen(existing).c_str(), GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(h != INVALID_HANDLE_VALUE, "OPEN_EXISTING read open succeeds",
	      "INVALID_HANDLE_VALUE");
	CHECK(_sfxCloseHandle(h) == 1, "_sfxCloseHandle on valid handle returns 1",
	      "non-1");

	/* Write-access open of an existing file must not truncate it. */
	h = _sfxOpenWin32File(widen(existing).c_str(), GENERIC_WRITE, OPEN_EXISTING, 0);
	CHECK(h != INVALID_HANDLE_VALUE, "OPEN_EXISTING write open succeeds",
	      "INVALID_HANDLE_VALUE");
	CHECK(_sfxCloseHandle(h) == 1, "close after write open returns 1",
	      "non-1");
	CHECK(slurp(existing) == "hello",
	      "write-access open preserves existing contents",
	      slurp(existing));

	/* CREATE_ALWAYS on an existing file: the shim treats it the same
	 * as OPEN_EXISTING (mode "rb+"), so it does NOT truncate.  This is
	 * a known divergence from Win32 semantics, but the shim is
	 * read-only for this test lane. */
	h = _sfxOpenWin32File(widen(existing).c_str(), GENERIC_WRITE, CREATE_ALWAYS, 0);
	CHECK(h != INVALID_HANDLE_VALUE, "CREATE_ALWAYS on existing file succeeds",
	      "INVALID_HANDLE_VALUE");
	CHECK(_sfxCloseHandle(h) == 1, "close after CREATE_ALWAYS returns 1",
	      "non-1");
	CHECK(slurp(existing) == "hello",
	      "CREATE_ALWAYS does not truncate (shim uses rb+)",
	      slurp(existing));

	/* CREATE_ALWAYS / OPEN_ALWAYS on a missing file create it. */
	const std::string created = dir + "/created.txt";
	h = _sfxOpenWin32File(widen(created).c_str(), GENERIC_WRITE, CREATE_ALWAYS, 0);
	CHECK(h != INVALID_HANDLE_VALUE, "CREATE_ALWAYS creates a missing file",
	      "INVALID_HANDLE_VALUE");
	CHECK(_sfxCloseHandle(h) == 1, "close after create returns 1", "non-1");
	CHECK(PathFileExistsW(widen(created).c_str()) != 0,
	      "created file exists on disk", "absent");

	const std::string opened = dir + "/opened.txt";
	h = _sfxOpenWin32File(widen(opened).c_str(), GENERIC_WRITE, OPEN_ALWAYS, 0);
	CHECK(h != INVALID_HANDLE_VALUE, "OPEN_ALWAYS creates a missing file",
	      "INVALID_HANDLE_VALUE");
	CHECK(_sfxCloseHandle(h) == 1, "close after OPEN_ALWAYS returns 1",
	      "non-1");

	/* A path in a nonexistent directory cannot be opened even with a
	 * creating disposition: fopen fails and the handle is invalid. */
	CHECK(_sfxOpenWin32File(widen(dir + "/no/such/file.txt").c_str(),
				GENERIC_WRITE, CREATE_ALWAYS, 0)
	      == INVALID_HANDLE_VALUE,
	      "open in a nonexistent directory fails", "handle");

	/* NULL handles are rejected by the close entry points. */
	CHECK(_sfxCloseHandle(NULL) == 0, "_sfxCloseHandle(NULL) returns 0",
	      "nonzero");
	CHECK(CloseHandle(NULL) == 0, "CloseHandle(NULL) returns 0", "nonzero");

	h = _sfxOpenWin32File(widen(created).c_str(), GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(h != INVALID_HANDLE_VALUE, "open for CloseHandle wrapper test",
	      "INVALID_HANDLE_VALUE");
	CHECK(CloseHandle(h) == 1, "CloseHandle on valid handle returns 1",
	      "non-1");
}

/* ------------------------------------------------------------------ */
/* 4. _sfxGetFileTime / _sfxSetFileTime + GetFileTime/SetFileTime      */
/* ------------------------------------------------------------------ */

static void test_file_time(const std::string &dir)
{
	section("_sfxGetFileTime / _sfxSetFileTime");

	const std::string f = dir + "/time.txt";
	write_file(f, "t");

	CHECK(_sfxGetFileTime(NULL, NULL, NULL, NULL) == 0,
	      "_sfxGetFileTime(NULL handle) returns 0", "nonzero");
	CHECK(GetFileTime(NULL, NULL, NULL, NULL) == 0,
	      "GetFileTime(NULL handle) returns 0", "nonzero");
	CHECK(_sfxSetFileTime(NULL, NULL, NULL, NULL) == 0,
	      "_sfxSetFileTime(NULL handle) returns 0", "nonzero");
	CHECK(SetFileTime(NULL, NULL, NULL, NULL) == 0,
	      "SetFileTime(NULL handle) returns 0", "nonzero");

	/* Pin the FILETIME conversion: the shim reads st_mtime and the
	 * 100ns-since-1601 epoch offset. */
	const long sec = 1700000000L;
	const long nsec = 123456700L;
	set_mtime(f, sec, nsec);

	void *h = _sfxOpenWin32File(widen(f).c_str(), GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(h != INVALID_HANDLE_VALUE, "open for GetFileTime test",
	      "INVALID_HANDLE_VALUE");

	FILETIME created, accessed, modified;
	CHECK(_sfxGetFileTime(h, &created, &accessed, &modified) == 1,
	      "_sfxGetFileTime on valid handle returns 1", "non-1");
	unsigned long long expected =
		((unsigned long long)sec + 11644473600ULL) * 10000000ULL +
		(unsigned long long)(nsec / 100);
	CHECK(filetime_ticks(modified) == expected,
	      "modified FILETIME matches mtime conversion", "mismatch");
	CHECK(filetime_ticks(created) == expected &&
	      filetime_ticks(accessed) == expected,
	      "created/accessed report the same ticks as modified", "mismatch");
	CHECK(_sfxGetFileTime(h, NULL, NULL, NULL) == 1,
	      "all-NULL out parameters are allowed", "non-1");
	CHECK(GetFileTime(h, NULL, NULL, &modified) == 1 &&
	      filetime_ticks(modified) == expected,
	      "GetFileTime wrapper returns the same ticks", "mismatch");

	/* A handle whose file disappeared fails the stat inside
	 * _sfxGetFileTime. */
	const std::string gone = dir + "/gone.txt";
	write_file(gone, "g");
	void *hg = _sfxOpenWin32File(widen(gone).c_str(), GENERIC_READ, OPEN_EXISTING, 0);
	CHECK(hg != INVALID_HANDLE_VALUE, "open for deleted-file test",
	      "INVALID_HANDLE_VALUE");
	CHECK(std::remove(gone.c_str()) == 0, "setup: unlink gone.txt", "failed");
	CHECK(_sfxGetFileTime(hg, NULL, NULL, &modified) == 0,
	      "_sfxGetFileTime on a deleted file returns 0", "nonzero");
	CHECK(_sfxCloseHandle(hg) == 1, "close deleted-file handle", "non-1");

	/* SetFileTime with both timestamps NULL is a no-op success. */
	long before_sec, before_nsec;
	read_mtime(f, before_sec, before_nsec);
	CHECK(_sfxSetFileTime(h, NULL, NULL, NULL) == 1,
	      "SetFileTime with all-NULL timestamps returns 1", "non-1");
	long after_sec, after_nsec;
	read_mtime(f, after_sec, after_nsec);
	CHECK(after_sec == before_sec && after_nsec == before_nsec,
	      "all-NULL SetFileTime leaves mtime unchanged", "mtime changed");

	/* Setting modified drives utimensat. */
	FILETIME target = make_filetime(1600000000ULL);
	CHECK(_sfxSetFileTime(h, NULL, NULL, &target) == 1,
	      "_sfxSetFileTime(modified) returns 1", "non-1");
	read_mtime(f, after_sec, after_nsec);
	CHECK(after_sec == 1600000000L && after_nsec == 0,
	      "mtime matches the requested FILETIME", "mismatch");

	/* When modified is NULL, created is used as the fallback. */
	FILETIME created_only = make_filetime(1500000000ULL);
	CHECK(_sfxSetFileTime(h, &created_only, NULL, NULL) == 1,
	      "_sfxSetFileTime(created only) returns 1", "non-1");
	read_mtime(f, after_sec, after_nsec);
	CHECK(after_sec == 1500000000L && after_nsec == 0,
	      "created timestamp is used when modified is NULL", "mismatch");

	/* A pre-epoch FILETIME clamps to unix 0 instead of underflowing. */
	FILETIME zero;
	zero.dwLowDateTime = 0;
	zero.dwHighDateTime = 0;
	CHECK(_sfxSetFileTime(h, NULL, NULL, &zero) == 1,
	      "_sfxSetFileTime(pre-epoch) returns 1", "non-1");
	read_mtime(f, after_sec, after_nsec);
	CHECK(after_sec == 0 && after_nsec == 0,
	      "pre-epoch FILETIME clamps to unix epoch", "not 0");

	/* The Win32 SetFileTime wrapper must match _sfxSetFileTime on a
	 * valid handle: set a known FILETIME, then read the mtime back
	 * through stat and _sfxGetFileTime. */
	const long wrapper_sec = 1400000000L;
	FILETIME wrapper_target = make_filetime((unsigned long long)wrapper_sec);
	CHECK(SetFileTime(h, NULL, NULL, &wrapper_target) == 1,
	      "SetFileTime(valid handle) returns 1", "non-1");
	read_mtime(f, after_sec, after_nsec);
	CHECK(after_sec == wrapper_sec && after_nsec == 0,
	      "SetFileTime(valid handle) sets mtime to the FILETIME",
	      "mismatch");
	FILETIME read_back;
	CHECK(_sfxGetFileTime(h, NULL, NULL, &read_back) == 1,
	      "_sfxGetFileTime after SetFileTime returns 1", "non-1");
	CHECK(filetime_ticks(read_back) ==
		      ((unsigned long long)wrapper_sec + 11644473600ULL) *
			      10000000ULL,
	      "SetFileTime is visible through _sfxGetFileTime", "mismatch");

	/* A zero (pre-epoch) FILETIME through the wrapper: the shim clamps
	 * to unix 0 and reports success -- pin the actual behaviour rather
	 * than assuming a Win32-style FALSE. */
	FILETIME wrapper_zero;
	wrapper_zero.dwLowDateTime = 0;
	wrapper_zero.dwHighDateTime = 0;
	CHECK(SetFileTime(h, NULL, NULL, &wrapper_zero) == 1,
	      "SetFileTime(zero FILETIME) returns 1 (shim clamps, no FALSE)",
	      "non-1");
	read_mtime(f, after_sec, after_nsec);
	CHECK(after_sec == 0 && after_nsec == 0,
	      "SetFileTime(zero FILETIME) clamps mtime to unix epoch",
	      "not 0");

	CHECK(_sfxCloseHandle(h) == 1, "close file-time handle", "non-1");
}

/* ------------------------------------------------------------------ */
/* 5. _sfxFillStatWide                                                 */
/* ------------------------------------------------------------------ */

static void test_fill_stat(const std::string &dir)
{
	section("_sfxFillStatWide");

	CHECK(_sfxFillStatWide(NULL, NULL, NULL, NULL) == -1,
	      "NULL path returns -1", "non--1");
	CHECK(_sfxFillStatWide(widen(dir + "/missing.txt").c_str(), NULL, NULL,
			       NULL) == -1,
	      "nonexistent file returns -1", "non--1");

	const std::string f = dir + "/stat.txt";
	write_file(f, "12345");
	set_mtime(f, 1600000000L, 500000000L);

	struct stat st;
	CHECK(stat(f.c_str(), &st) == 0, "setup: stat", "failed");

	unsigned long mode = 0;
	long long size = 0;
	time_t mtime = 0;
	CHECK(_sfxFillStatWide(widen(f).c_str(), &mode, &size, &mtime) == 0,
	      "_sfxFillStatWide on existing file returns 0", "non-0");
	CHECK(mode == (unsigned long)st.st_mode, "mode matches stat",
	      "mismatch");
	CHECK(size == (unsigned long long)st.st_size, "size matches stat",
	      "mismatch");
	CHECK(mtime == (unsigned long long)st.st_mtim.tv_sec,
	      "mtime matches stat", "mismatch");
	CHECK(_sfxFillStatWide(widen(f).c_str(), NULL, NULL, NULL) == 0,
	      "all-NULL out parameters are allowed", "non-0");

	std::wstring bad = widen(dir + "/");
	bad += L'\u00e9';
	CHECK(_sfxFillStatWide(bad.c_str(), &mode, &size, &mtime) == -1,
	      "unconvertible wide path returns -1", "non--1");
}

/* ------------------------------------------------------------------ */
/* 6. fileWin32CreateFile_Wide                                         */
/* ------------------------------------------------------------------ */

static void test_create_file_wide(const std::string &dir)
{
	section("fileWin32CreateFile_Wide");

	const std::string f = dir + "/wide.txt";
	write_file(f, "w");

	CHECK(fileWin32CreateFile_Wide(NULL, GENERIC_READ, 0, NULL,
				       OPEN_EXISTING, 0, NULL, NULL)
	      == INVALID_HANDLE_VALUE,
	      "NULL name returns INVALID_HANDLE_VALUE", "handle");
	CHECK(fileWin32CreateFile_Wide(widen(dir + "/missing.txt").c_str(),
				       GENERIC_READ, 0, NULL, OPEN_EXISTING, 0,
				       NULL, NULL) == INVALID_HANDLE_VALUE,
	      "OPEN_EXISTING on a missing file fails", "handle");

	void *h = fileWin32CreateFile_Wide(widen(f).c_str(), GENERIC_READ, 0,
					   NULL, OPEN_EXISTING, 0, NULL, NULL);
	CHECK(h != INVALID_HANDLE_VALUE,
	      "OPEN_EXISTING read via the C++ entry point succeeds",
	      "INVALID_HANDLE_VALUE");
	CHECK(_sfxCloseHandle(h) == 1, "close wide-created handle", "non-1");

	/* Creating dispositions: CREATE_NEW on a non-existent path must
	 * create the file and return a usable handle (the shim opens
	 * "wb+", so the file starts empty). */
	const std::string fresh = dir + "/wide_new.txt";
	h = fileWin32CreateFile_Wide(widen(fresh).c_str(), GENERIC_WRITE, 0,
				     NULL, CREATE_NEW, 0, NULL, NULL);
	CHECK(h != INVALID_HANDLE_VALUE && h != NULL,
	      "CREATE_NEW on a missing file returns a usable handle",
	      "INVALID_HANDLE_VALUE/NULL");
	CHECK(_sfxCloseHandle(h) == 1, "close CREATE_NEW handle", "non-1");
	CHECK(PathFileExistsW(widen(fresh).c_str()) != 0,
	      "CREATE_NEW file exists on disk", "absent");
	CHECK(slurp(fresh).empty(), "CREATE_NEW file is empty",
	      slurp(fresh));

	/* CREATE_NEW on an existing path must fail (the shim checks the
	 * stat before fopen). */
	CHECK(fileWin32CreateFile_Wide(widen(f).c_str(), GENERIC_WRITE, 0,
				       NULL, CREATE_NEW, 0, NULL, NULL)
	      == INVALID_HANDLE_VALUE,
	      "CREATE_NEW on an existing file fails", "handle");

	/* CREATE_ALWAYS on a non-existent path also creates the file. */
	const std::string always = dir + "/wide_always.txt";
	h = fileWin32CreateFile_Wide(widen(always).c_str(), GENERIC_WRITE, 0,
				     NULL, CREATE_ALWAYS, 0, NULL, NULL);
	CHECK(h != INVALID_HANDLE_VALUE && h != NULL,
	      "CREATE_ALWAYS on a missing file returns a usable handle",
	      "INVALID_HANDLE_VALUE/NULL");
	CHECK(_sfxCloseHandle(h) == 1, "close CREATE_ALWAYS handle", "non-1");
	CHECK(PathFileExistsW(widen(always).c_str()) != 0,
	      "CREATE_ALWAYS file exists on disk", "absent");
	CHECK(slurp(always).empty(), "CREATE_ALWAYS file is empty",
	      slurp(always));
}

/* ------------------------------------------------------------------ */
/* 7. MultiByteToWideChar                                              */
/* ------------------------------------------------------------------ */

static void test_multi_to_wide(void)
{
	section("MultiByteToWideChar");

	CHECK(MultiByteToWideChar(0, 0, NULL, 3, NULL, 0) == 0,
	      "NULL src returns 0", "nonzero");

	/* ASCII, count pass and fill pass. */
	const char *ascii = "hello";
	CHECK(MultiByteToWideChar(0, 0, ascii, 5, NULL, 0) == 5,
	      "count pass reports 5 wide chars", "mismatch");
	wchar_t dst[8] = {};
	CHECK(MultiByteToWideChar(0, 0, ascii, 5, dst, 5) == 5 &&
	      dst[0] == L'h' && dst[4] == L'o',
	      "fill pass converts ASCII", "mismatch");
	CHECK(MultiByteToWideChar(0, 0, ascii, 5, dst, 4) == 0,
	      "fill pass with dst_chars one short fails", "nonzero");

	/* src_len < 0 adds a terminator to the count and the fill.
	 * Note: this shim's MultiByteToWideChar returns the count INCLUDING
	 * the terminator (divergence from Win32, but the shim is read-only). */
	CHECK(MultiByteToWideChar(0, 0, "hi", -1, NULL, 0) == 3,
	      "NUL-terminated count includes the terminator", "mismatch");
	std::memset(dst, 0x7f, sizeof(dst));
	CHECK(MultiByteToWideChar(0, 0, "hi", -1, dst, 3) == 3 &&
	      dst[0] == L'h' && dst[1] == L'i' && dst[2] == 0,
	      "NUL-terminated fill writes the terminator (returns count incl. it)",
	      "mismatch");
	CHECK(MultiByteToWideChar(0, 0, "hi", -1, dst, 2) == 0,
	      "NUL-terminated fill with no room for the terminator fails",
	      "nonzero");

	/* Empty input. */
	CHECK(MultiByteToWideChar(0, 0, ascii, 0, NULL, 0) == 0,
	      "src_len 0 count is 0", "nonzero");
	CHECK(MultiByteToWideChar(0, 0, ascii, 0, dst, 4) == 0,
	      "src_len 0 fill is 0", "nonzero");

	/* Explicit src_len truncates the input. */
	CHECK(MultiByteToWideChar(0, 0, ascii, 2, dst, 8) == 2 &&
	      dst[0] == L'h' && dst[1] == L'e',
	      "explicit src_len limits conversion", "mismatch");

	/* 2-byte UTF-8 (U+00E9). */
	const char e9[] = { (char)0xC3, (char)0xA9, 0 };
	CHECK(MultiByteToWideChar(0, 0, e9, 2, dst, 4) == 1 &&
	      dst[0] == 0x00E9,
	      "2-byte UTF-8 decodes to U+00E9", "mismatch");

	/* 3-byte UTF-8 (U+20AC euro sign). */
	const char euro[] = { (char)0xE2, (char)0x82, (char)0xAC, 0 };
	CHECK(MultiByteToWideChar(0, 0, euro, 3, dst, 4) == 1 &&
	      dst[0] == 0x20AC,
	      "3-byte UTF-8 decodes to U+20AC", "mismatch");

	/* 4-byte UTF-8 (U+1F600) becomes a surrogate pair. */
	const char emoji[] = { (char)0xF0, (char)0x9F, (char)0x98,
			       (char)0x80, 0 };
	CHECK(MultiByteToWideChar(0, 0, emoji, 4, NULL, 0) == 2,
	      "4-byte UTF-8 counts as two wide chars", "mismatch");
	CHECK(MultiByteToWideChar(0, 0, emoji, 4, dst, 2) == 2 &&
	      dst[0] == 0xD83D && dst[1] == 0xDE00,
	      "4-byte UTF-8 decodes to a surrogate pair", "mismatch");
	CHECK(MultiByteToWideChar(0, 0, emoji, 4, dst, 1) == 0,
	      "surrogate pair with one slot left fails", "nonzero");

	/* Invalid sequences are rejected on both passes. */
	CHECK(MultiByteToWideChar(0, 0, "\xFF", 1, dst, 4) == 0,
	      "invalid leading byte 0xFF returns 0", "nonzero");
	CHECK(MultiByteToWideChar(0, 0, "\xFF", 1, NULL, 0) == 0,
	      "invalid leading byte fails the count pass too", "nonzero");
	const char lone_lead[] = { (char)0xC3, 0 };
	CHECK(MultiByteToWideChar(0, 0, lone_lead, 1, dst, 4) == 0,
	      "truncated 2-byte sequence returns 0", "nonzero");
	const char truncated3[] = { (char)0xE2, (char)0x82, 0 };
	CHECK(MultiByteToWideChar(0, 0, truncated3, 2, dst, 4) == 0,
	      "truncated 3-byte sequence returns 0", "nonzero");
	const char bad_cont[] = { (char)0xC3, 'A', 0 };
	CHECK(MultiByteToWideChar(0, 0, bad_cont, 2, dst, 4) == 0,
	      "non-continuation second byte returns 0", "nonzero");
	/* Encoded surrogates (ED A0 80 == U+D800) are invalid UTF-8. */
	const char surr[] = { (char)0xED, (char)0xA0, (char)0x80, 0 };
	CHECK(MultiByteToWideChar(0, 0, surr, 3, dst, 4) == 0,
	      "encoded surrogate returns 0", "nonzero");
}

/* ------------------------------------------------------------------ */
/* 8. WideCharToMultiByte                                              */
/* ------------------------------------------------------------------ */

static void test_wide_to_multi(void)
{
	section("WideCharToMultiByte");

	int used_default = 12345;
	CHECK(WideCharToMultiByte(0, 0, NULL, 3, NULL, 0, NULL,
				  &used_default) == 0,
	      "NULL src returns 0", "nonzero");
	CHECK(used_default == 0, "used_default is reset to 0 even on failure",
	      "nonzero");

	/* ASCII, count pass and fill pass. */
	const wchar_t abc[] = { L'a', L'b', L'c', 0 };
	char out[16] = {};
	CHECK(WideCharToMultiByte(0, 0, abc, 3, NULL, 0, NULL, NULL) == 3,
	      "count pass reports 3 bytes", "mismatch");
	CHECK(WideCharToMultiByte(0, 0, abc, 3, out, 3, NULL, NULL) == 3 &&
	      std::memcmp(out, "abc", 3) == 0,
	      "fill pass converts ASCII", "mismatch");
	CHECK(WideCharToMultiByte(0, 0, abc, 3, out, 2, NULL, NULL) == 0,
	      "fill pass with dst_bytes one short fails", "nonzero");

	/* src_len < 0 adds a terminator.
	 * Note: this shim's WideCharToMultiByte returns the count INCLUDING
	 * the terminator (divergence from Win32, but the shim is read-only). */
	CHECK(WideCharToMultiByte(0, 0, abc, -1, NULL, 0, NULL, NULL) == 4,
	      "NUL-terminated count includes the terminator", "mismatch");
	std::memset(out, 0x7f, sizeof(out));
	CHECK(WideCharToMultiByte(0, 0, abc, -1, out, 4, NULL, NULL) == 4 &&
	      std::memcmp(out, "abc", 3) == 0 && out[3] == 0,
	      "NUL-terminated fill writes the terminator (returns count incl. it)",
	      "mismatch");
	CHECK(WideCharToMultiByte(0, 0, abc, -1, out, 3, NULL, NULL) == 0,
	      "NUL-terminated fill with no room for the terminator fails",
	      "nonzero");

	/* Empty input. */
	CHECK(WideCharToMultiByte(0, 0, abc, 0, NULL, 0, NULL, NULL) == 0,
	      "src_len 0 count is 0", "nonzero");
	CHECK(WideCharToMultiByte(0, 0, abc, 0, out, 4, NULL, NULL) == 0,
	      "src_len 0 fill is 0", "nonzero");

	/* 2-byte UTF-8 (U+00E9). */
	const wchar_t e9[] = { (wchar_t)0x00E9, 0 };
	CHECK(WideCharToMultiByte(0, 0, e9, 1, out, 4, NULL, NULL) == 2 &&
	      (unsigned char)out[0] == 0xC3 && (unsigned char)out[1] == 0xA9,
	      "U+00E9 encodes as 2 bytes", "mismatch");

	/* 3-byte UTF-8 (U+20AC). */
	const wchar_t euro[] = { (wchar_t)0x20AC, 0 };
	CHECK(WideCharToMultiByte(0, 0, euro, 1, out, 4, NULL, NULL) == 3 &&
	      (unsigned char)out[0] == 0xE2 && (unsigned char)out[1] == 0x82 &&
	      (unsigned char)out[2] == 0xAC,
	      "U+20AC encodes as 3 bytes", "mismatch");

	/* Surrogate pair (U+1F600) becomes 4 bytes. */
	const wchar_t emoji[] = { (wchar_t)0xD83D, (wchar_t)0xDE00, 0 };
	CHECK(WideCharToMultiByte(0, 0, emoji, 2, NULL, 0, NULL, NULL) == 4,
	      "surrogate pair counts as 4 bytes", "mismatch");
	CHECK(WideCharToMultiByte(0, 0, emoji, 2, out, 4, NULL, NULL) == 4 &&
	      (unsigned char)out[0] == 0xF0 && (unsigned char)out[1] == 0x9F &&
	      (unsigned char)out[2] == 0x98 && (unsigned char)out[3] == 0x80,
	      "surrogate pair encodes as 4 bytes", "mismatch");
	CHECK(WideCharToMultiByte(0, 0, emoji, 2, out, 3, NULL, NULL) == 0,
	      "4-byte encoding with dst_bytes one short fails", "nonzero");

	/* Lone surrogates are not rejected: they fall through to the
	 * 3-byte BMP branch and are emitted as WTF-8.  Pin the current
	 * behaviour so a change is a conscious decision. */
	const wchar_t lone_high[] = { (wchar_t)0xD800, 0 };
	CHECK(WideCharToMultiByte(0, 0, lone_high, 1, out, 4, NULL, NULL)
	      == 3 &&
	      (unsigned char)out[0] == 0xED && (unsigned char)out[1] == 0xA0 &&
	      (unsigned char)out[2] == 0x80,
	      "lone high surrogate encodes as 3 bytes (WTF-8)", "mismatch");
	const wchar_t lone_low[] = { (wchar_t)0xDC00, 0 };
	CHECK(WideCharToMultiByte(0, 0, lone_low, 1, out, 4, NULL, NULL)
	      == 3 &&
	      (unsigned char)out[0] == 0xED && (unsigned char)out[1] == 0xB0 &&
	      (unsigned char)out[2] == 0x80,
	      "lone low surrogate encodes as 3 bytes (WTF-8)", "mismatch");
}

/* ------------------------------------------------------------------ */

int main(void)
{
	/* The wcstombs-based shims depend on the C locale for rejecting
	 * non-ASCII wide paths; pin it so the tests are deterministic. */
	std::setlocale(LC_ALL, "C");

	char tmpl[] = "/tmp/saucefx-misctest-XXXXXX";
	char *dir_c = mkdtemp(tmpl);
	if (!dir_c)
		fail(__FILE__, __LINE__, "mkdtemp failed", std::strerror(errno));
	const std::string dir(dir_c);

	test_path_file_exists(dir);
	test_mkdir(dir);
	test_open_close(dir);
	test_file_time(dir);
	test_fill_stat(dir);
	test_create_file_wide(dir);
	test_multi_to_wide();
	test_wide_to_multi();

	/* Remove the scratch tree (std::filesystem is test-only; the
	 * shim itself only uses POSIX calls). */
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	if (ec)
		std::fprintf(stderr,
			     "misctest: warning: scratch tree not removed: %s\n",
			     ec.message().c_str());

	std::printf("misctest: all sections passed\n");
	return 0;
}
