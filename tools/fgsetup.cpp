// WinFace setup back-end. The WinFace app drives it with --json (one JSON object per line on stdout);
// it also works by hand from an ADMINISTRATOR terminal.
//   status | profiles | cameras | logs                    (read-only)
//   enroll <name> [--json]     capture a face profile with the C++ engine (max 3)
//   remove <name>
//   password [--stdin]         Windows password -> TPM (lock screen) + DPAPI (test); verified with Windows first
//   verify                     check the saved password with Windows
//   mode off|test|lock
//   set <Setting> <value>      Camera | SearchMs | ChallengeMs | MaxFails | Strictness | Sounds
//   test [--json]              full face check (scan + liveness + head turn) without signing in
//   erase                      delete faces, stored password (+ its TPM keys), log contents and all settings
//   intruders [get <id> | delete <id|all>]   encrypted intruder photos (list / view / delete)
//   unlock-reset               clear a face-unlock lockout (the app, after UAC)
//   events-task install|remove the SYSTEM task that reports PIN/password sign-ins; auth-event is what it runs
//   update-task install|remove the per-user task that runs WinFaceUpdater.exe --background
//   tpm-cleanup [all]          (runs as SYSTEM via a one-off task) delete old / all WinFace TPM keys
// Privacy: never prints the password; face data stays in %ProgramData%\WinFace (admin-only).
#include <windows.h>
#include <conio.h>
#include <wincrypt.h>

#pragma comment(lib, "crypt32.lib")
#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <string>

#include "../cp/common.h"
#include "../cp/intruder.h"
#include "../cp/secret.h"
#include "../engine/camera.h"
#include "../engine/decide.h"
#include "../engine/profiles.h"

using namespace fg;

static bool g_json = false;

// ---------- small helpers ----------
static std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::string jstr(const std::string& s) {   // JSON string literal
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, 8, "\\u%04x", c); o += b; }
        else o += c;
    }
    return o + "\"";
}
static std::string jstr(const std::wstring& s) { return jstr(utf8(s)); }
static void emit(const std::string& obj) { fputs(obj.c_str(), stdout); fputc('\n', stdout); fflush(stdout); }
static void say(const char* human, const std::string& json_obj) { if (g_json) emit(json_obj); else printf("%s\n", human); }
static int fail(const std::string& msg, int code) {
    if (g_json) emit("{\"t\":\"error\",\"msg\":" + jstr(msg) + "}"); else printf("error: %s\n", msg.c_str());
    return code;
}

static std::wstring install_dir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L'\\'));
}

static bool is_admin() {
    BOOL admin = FALSE;
    PSID grp = nullptr;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &grp)) {
        CheckTokenMembership(nullptr, grp, &admin);
        FreeSid(grp);
    }
    return admin;
}

static std::wstring current_sid() {
    HANDLE tok;
    std::wstring r;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return r;
    BYTE buf[256];
    DWORD n = 0;
    LPWSTR s = nullptr;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof buf, &n) && ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &s)) {
        r = s;
        LocalFree(s);
    }
    CloseHandle(tok);
    return r;
}

static bool set_reg(const wchar_t* name, DWORD v) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WinFace", 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr)) return false;
    bool ok = RegSetValueExW(k, name, 0, REG_DWORD, (BYTE*)&v, sizeof v) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
}

static bool set_reg_sz(const wchar_t* name, const std::wstring& v) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WinFace", 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr)) return false;
    bool ok = RegSetValueExW(k, name, 0, REG_SZ, (BYTE*)v.c_str(), DWORD((v.size() + 1) * 2)) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
}

static std::wstring read_hidden(const wchar_t* prompt) {
    wprintf(L"%s", prompt);
    std::wstring s;
    for (;;) {
        wint_t c = _getwch();
        if (c == L'\r' || c == L'\n') break;
        if (c == 8) { if (!s.empty()) s.pop_back(); continue; }
        if (c == 3) { s.clear(); break; }
        s.push_back((wchar_t)c);
    }
    wprintf(L"\n");
    return s;
}

// one line of UTF-8 from the app's private stdin pipe (never from the command line)
static std::wstring read_stdin_line() {
    std::string b;
    char c;
    DWORD n;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    while (ReadFile(in, &c, 1, &n, nullptr) && n == 1 && c != '\n') if (c != '\r') b.push_back(c);
    int wn = MultiByteToWideChar(CP_UTF8, 0, b.c_str(), (int)b.size(), nullptr, 0);
    std::wstring w(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, b.c_str(), (int)b.size(), w.data(), wn);
    SecureZeroMemory(b.data(), b.size());
    return w;
}

static double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

static double sharpness(const Image& c) {
    double sum = 0, sq = 0;
    int n = 0;
    auto g = [&](int x, int y) { const uint8_t* p = c.row(y) + x * 3; return 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2]; };
    for (int y = 1; y < c.h - 1; ++y)
        for (int x = 1; x < c.w - 1; ++x) {
            double l = g(x - 1, y) + g(x + 1, y) + g(x, y - 1) + g(x, y + 1) - 4 * g(x, y);
            sum += l; sq += l * l; ++n;
        }
    double m = sum / n;
    return sq / n - m * m;
}

// 478 landmarks, centred on the face and scaled by face height (for the app's live mesh)
static std::string mesh_json(const Face& f) {
    std::string s = "[";
    float cx = (f.x0 + f.x1) / 2.0f, cy = (f.y0 + f.y1) / 2.0f, h = float(std::max(1, f.y1 - f.y0));
    char b[32];
    for (size_t i = 0; i < f.pts.size(); ++i) {
        snprintf(b, sizeof b, "%s%.3f,%.3f", i ? "," : "", (f.pts[i][0] - cx) / h, (f.pts[i][1] - cy) / h);
        s += b;
    }
    return s + "]";
}

struct Engine3 {   // the three models, loaded once
    Ort::Env env{ORT_LOGGING_LEVEL_ERROR, "winface"};
    FaceMesh mesh;
    Recognizer rec;
    Texture tex;
    explicit Engine3(const std::wstring& md) : mesh(env, md), rec(env, md), tex(env, md) {}
};

// A camera is remembered by the stable start of its device path, e.g. usb#vid_0408&pid_5496&mi_00
static std::wstring camera_fragment(std::wstring v) {
    std::transform(v.begin(), v.end(), v.begin(), [](wchar_t ch) { return (wchar_t)towlower(ch); });
    if (v.rfind(L"\\\\?\\", 0) == 0) v = v.substr(4);
    size_t h1 = v.find(L'#'), h2 = h1 == std::wstring::npos ? h1 : v.find(L'#', h1 + 1);
    return h2 != std::wstring::npos ? v.substr(0, h2) : v;
}

static void emit_camera(const Camera& cam) {
    if (g_json)
        emit("{\"t\":\"camera\",\"name\":" + jstr(cam.info().name) + ",\"format\":" + jstr(cam.info().format) + "}");
    else
        printf("camera: %ls, %s\n", cam.info().name.c_str(), cam.info().format.c_str());
}

// ---------- commands ----------
static int enroll(const std::string& name) {
    if (name.empty() || name.size() > 32) return fail("name must be 1-32 characters", 1);
    std::wstring prof_path = fgcp::data_dir() + L"\\profiles.bin";
    Profiles profiles;
    load_profiles(prof_path, profiles);
    if (!profiles.count(name) && profiles.size() >= kMaxProfiles) return fail("already 3 faces - remove one first", 1);
    Ort::InitApi();
    Engine3 e(install_dir() + L"\\models");
    auto cfg = fgcp::Config::load();
    Camera cam(cfg.camera);
    if (!cam.open()) return fail("camera: " + cam.error(), 2);
    emit_camera(cam);

    struct Pose { const char* say; float y0, y1, p0, p1; };
    const Pose poses[] = {{"Look straight at the camera", -8, 8, -8, 8}, {"Slowly turn your head LEFT", -35, -12, -15, 15},
                          {"Slowly turn your head RIGHT", 12, 35, -15, 15}, {"Tilt your head UP a little", -15, 15, -30, -10},
                          {"Tilt your head DOWN a little", -15, 15, 10, 30}};
    const int per_pose = 15, n_poses = 5;
    std::vector<Embedding> embs;
    Image frame;
    uint64_t seq = 0;
    double ts = 0, t_last = 0, ir_peak = 0;
    auto mean_luma = [](const Image& img) {
        double sum = 0; long n = 0;
        for (int y = 0; y < img.h; y += 8) {
            const uint8_t* r = img.row(y);
            for (int x = 0; x < img.w; x += 8) { sum += r[x * img.ch]; ++n; }
        }
        return n ? sum / n : 0.0;
    };
    for (int pi = 0; pi < n_poses; ++pi) {
        const Pose& ps = poses[pi];
        int got = 0;
        if (!g_json) printf("\n  >> %s\n", ps.say);
        while (got < per_pose) {
            if (!cam.next(frame, seq, ts, 1000)) return fail("camera stopped", 2);
            if (cam.info().infrared) {
                double luma = mean_luma(frame);
                ir_peak = std::max(ir_peak * 0.98, luma);
                if (luma < 1.5 || luma > 245.0 || (ir_peak > 4.0 && luma < ir_peak * 0.65)) continue;
            }
            auto f = e.mesh.process(frame);
            std::string msg;
            if (!f) {
                msg = "• No face - sit in front of the camera";
            } else {
                double scale = frame.w > 0 ? double(frame.w) / 1280.0 : 1.0;
                int wmin = std::max(40, int(std::lround(170.0 * scale)));
                int wmax = std::max(wmin + 20, int(std::lround(330.0 * scale)));
                int w = f->width();
                auto add_err = [&](const char* s) { if (!msg.empty()) msg += "\n"; msg += "• "; msg += s; };
                if (w < wmin) add_err("Move closer");
                else if (w > wmax) add_err("Move back a little");
                if (f->yaw < ps.y0 || f->yaw > ps.y1 || f->pitch < ps.p0 || f->pitch > ps.p1) add_err(ps.say);
                if (sharpness(Recognizer::align112(frame, *f)) < 60) add_err("Hold still");
                if (msg.empty()) { embs.push_back(e.rec.embed(frame, *f)); ++got; msg = "Capturing..."; }
            }
            if (now_ms() - t_last > 60) {
                t_last = now_ms();
                if (g_json) {
                    char b[512];
                    snprintf(b, sizeof b, "{\"t\":\"frame\",\"pose\":%d,\"poses\":%d,\"got\":%d,\"per\":%d,\"say\":%s,\"msg\":%s,\"yaw\":%.1f,\"pitch\":%.1f,\"mesh\":",
                             pi, n_poses, got, per_pose, jstr(std::string(ps.say)).c_str(), jstr(msg).c_str(),
                             f ? f->yaw : 0.f, f ? f->pitch : 0.f);
                    emit(std::string(b) + (f ? mesh_json(*f) : "[]") + "}");
                } else {
                    std::string one = msg;
                    for (char& ch : one) if (ch == '\n') ch = ' ';
                    printf("\r     %2d/%d  %-60s", got, per_pose, one.c_str());
                }
            }
        }
    }
    cam.close();
    Embedding c{};
    for (auto& v : embs) for (int i = 0; i < 512; ++i) c[i] += v[i];
    double n = 0;
    for (float v : c) n += double(v) * v;
    for (float& v : c) v = float(v / std::sqrt(n));
    std::string similar;
    for (auto& [other, t] : profiles)
        if (other != name && match_score(t, c) > 0.42f) similar = other;
    profiles[name] = embs;
    CreateDirectoryW(fgcp::data_dir().c_str(), nullptr);
    if (!save_profiles(prof_path, profiles)) return fail("cannot save faces (run as administrator)", 3);
    // automatic camera choice: from now on use exactly the camera this face was captured with (the lock screen
    // must never pick a different one, e.g. an external webcam plugged in later)
    if (cfg.camera.empty()) set_reg_sz(L"Camera", camera_fragment(cam.info().symlink));
    set_reg_sz(L"CameraInstance", camera_instance(cam.info().symlink));   // pinned: a different device needs confirming
    fgcp::LockState::set_string(L"CameraChanged", L"");
    char b[200];
    snprintf(b, sizeof b, "{\"t\":\"done\",\"ok\":true,\"name\":%s,\"captures\":%zu,\"similar_to\":%s}", jstr(name).c_str(),
             embs.size(), jstr(similar).c_str());
    say(("Saved face '" + name + "'" + (similar.empty() ? "" : " (warning: looks like '" + similar + "')")).c_str(), b);
    return 0;
}

static int remove_profile(const std::string& name) {
    std::wstring p = fgcp::data_dir() + L"\\profiles.bin";
    Profiles profiles;
    load_profiles(p, profiles);
    if (!profiles.erase(name)) return fail("no face named '" + name + "'", 1);
    if (profiles.empty()) DeleteFileW(p.c_str()); else save_profiles(p, profiles);
    say(("removed '" + name + "'").c_str(), "{\"t\":\"done\",\"ok\":true}");
    return 0;
}

static std::vector<std::wstring> msa_names() {
    std::vector<std::wstring> out;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\IdentityCRL\\UserExtendedProperties", 0, KEY_READ, &k)) return out;
    wchar_t nm[256];
    for (DWORD i = 0;; ++i) {
        DWORD n = 256;
        if (RegEnumKeyExW(k, i, nm, &n, nullptr, nullptr, nullptr, nullptr)) break;
        out.push_back(nm);
    }
    RegCloseKey(k);
    return out;
}

// same check `runas` does; local accounts too. Returns the account that accepted the password, or empty.
static std::wstring check_password(const std::wstring& pw) {
    HANDLE tok = nullptr;
    for (auto& email : msa_names())
        if (LogonUserW(email.c_str(), L"MicrosoftAccount", pw.c_str(), LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &tok)) {
            CloseHandle(tok);
            return L"MicrosoftAccount\\" + email;
        }
    wchar_t user[256];
    DWORD n = 256;
    if (GetUserNameW(user, &n) && LogonUserW(user, L".", pw.c_str(), LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &tok)) {
        CloseHandle(tok);
        return std::wstring(L".\\") + user;
    }
    return L"";
}

static int verify() {
    fgcp::SecurePassword pw;
    std::wstring err;
    if (!fgcp::dpapi_load(pw, err)) return fail("no saved password", 2);
    std::wstring who = check_password(pw.value);
    say(who.empty() ? "Windows REJECTED the saved password" : "Windows ACCEPTED the saved password",
        "{\"t\":\"done\",\"ok\":" + std::string(who.empty() ? "false" : "true") + ",\"account\":" + jstr(who) + "}");
    return who.empty() ? 1 : 0;
}

static int tpm_cleanup_as_system(bool all);

static int password(bool from_stdin) {
    std::wstring a, b;
    if (from_stdin) {
        a = read_stdin_line();
        b = a;
    } else {
        printf("Your Windows (Microsoft account) password is stored encrypted by the TPM, readable only by the lock screen.\n"
               "It is never shown or logged. Your PIN will NOT work here - it must be the account password.\n\n");
        a = read_hidden(L"Password: ");
        b = read_hidden(L"Again:    ");
    }
    auto wipe = [&] { SecureZeroMemory(a.data(), a.size() * 2); SecureZeroMemory(b.data(), b.size() * 2); };
    if (a.empty() || a != b) { wipe(); return fail("passwords empty or different - nothing saved", 1); }
    std::wstring who = check_password(a);
    if (who.empty()) { wipe(); return fail("Windows did not accept this password - nothing saved", 1); }
    std::wstring err, err2;
    bool ok_tpm = fgcp::tpm_store(a, err);
    bool ok_dp = fgcp::dpapi_store(a, err2);
    wipe();
    if (!ok_tpm) return fail("TPM: " + utf8(err), 2);
    set_reg_sz(L"UserSid", current_sid());
    tpm_cleanup_as_system(false);   // keys of earlier passwords are no longer needed
    say("Password saved (TPM) and linked to this account.",
        "{\"t\":\"done\",\"ok\":true,\"account\":" + jstr(who) + ",\"test_copy\":" + (ok_dp ? "true" : "false") + "}");
    return 0;
}

// The TPM keys are SYSTEM-only (see secret.h), so an admin cannot delete them. Run `fgsetup tpm-cleanup` once as
// SYSTEM through a one-off scheduled task, wait for it, then remove the task. Returns the keys still left.
static int tpm_cleanup_as_system(bool all) {
    int left = fgcp::tpm_delete_keys(!all);   // works directly if we already are SYSTEM
    if (left == 0) return 0;
    const wchar_t* task = L"WinFace TPM cleanup";
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    auto run = [](std::wstring cmd) {
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
        WaitForSingleObject(pi.hProcess, 30000);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return (int)code;
    };
    std::wstring tr = L"\\\"" + std::wstring(exe) + L"\\\" tpm-cleanup" + (all ? L" all" : L"");
    if (run(L"schtasks.exe /create /f /tn \"" + std::wstring(task) + L"\" /sc once /st 00:00 /ru SYSTEM /rl HIGHEST /tr \"" + tr + L"\"") == 0 &&
        run(L"schtasks.exe /run /tn \"" + std::wstring(task) + L"\"") == 0) {
        for (int i = 0; i < 60 && left > 0; ++i) {   // up to ~15 s
            Sleep(250);
            left = fgcp::tpm_delete_keys(!all);      // as admin this only counts what is left
        }
    }
    run(L"schtasks.exe /delete /f /tn \"" + std::wstring(task) + L"\"");
    return left;
}

static int tpm_cleanup(bool all) {
    int deleted = 0, left = fgcp::tpm_delete_keys(!all, &deleted);
    say(("deleted " + std::to_string(deleted) + " key(s), " + std::to_string(left) + " left").c_str(),
        "{\"t\":\"done\",\"ok\":" + std::string(left == 0 ? "true" : "false") + ",\"deleted\":" + std::to_string(deleted) + "}");
    return left == 0 ? 0 : 1;
}

// Everything WinFace stored on this PC, gone: faces, password (files + TPM keys), log contents, settings.
static int erase() {
    set_reg(L"Enabled", 0);   // first: the lock screen stops using face unlock right away
    std::wstring dir = fgcp::data_dir();
    bool faces = DeleteFileW((dir + L"\\profiles.bin").c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
    fgcp::erase_password_files();
    bool pw = GetFileAttributesW((dir + L"\\secret.tpm").c_str()) == INVALID_FILE_ATTRIBUTES;
    // keep the log file (and its permissions), just empty it
    HANDLE h = CreateFileW((dir + L"\\log.txt").c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, TRUNCATE_EXISTING, 0, nullptr);
    bool log = h != INVALID_HANDLE_VALUE || GetLastError() == ERROR_FILE_NOT_FOUND;
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WinFace", 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
        for (const wchar_t* v : {L"UserSid", L"TestMode", L"Scenarios", L"Camera", L"SearchMs", L"ChallengeMs", L"MaxFails",
                                 L"Strictness", L"Sounds", L"Action", L"FlashCheck", L"PinAfterRestart", L"PinAfterHours",
                                 L"IntruderPhotos", L"CameraInstance", L"ExtraChecks"})
            RegDeleteValueW(k, v);
        RegCloseKey(k);
    }
    fgcp::intruder_erase_all();
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WinFace\\State", KEY_WOW64_64KEY, 0);
    int keys_left = tpm_cleanup_as_system(true);
    char b[200];
    snprintf(b, sizeof b, "{\"t\":\"done\",\"ok\":%s,\"faces\":%s,\"password\":%s,\"log\":%s,\"tpm_keys_left\":%d}",
             faces && pw && log && keys_left == 0 ? "true" : "false", faces ? "true" : "false", pw ? "true" : "false",
             log ? "true" : "false", keys_left);
    say(keys_left == 0 ? "Erased: faces, password (and its TPM keys), log, settings."
                       : "Erased faces, password, log and settings; some old TPM keys could not be removed.", b);
    return faces && pw && log ? 0 : 1;
}

// Before v1.0 the product was called FaceGate: move its data to the WinFace locations (run by the installers).
// Existing WinFace files are never overwritten; running it again does nothing.
#ifdef WINFACE_MIGRATE_TEST   // fgsetup_migratetest: same code on a scratch HKCU key (see tools/migratetest.ps1)
static const HKEY kMigRoot = HKEY_CURRENT_USER;
static const wchar_t* kMigOld = L"Software\\WinFaceMigrateTest\\FaceGate";
static const wchar_t* kMigNew = L"Software\\WinFaceMigrateTest\\WinFace";
#else
static const HKEY kMigRoot = HKEY_LOCAL_MACHINE;
static const wchar_t* kMigOld = L"SOFTWARE\\FaceGate";
static const wchar_t* kMigNew = L"SOFTWARE\\WinFace";
#endif

static int migrate() {
    auto move_dir = [](const std::wstring& from, const std::wstring& to) {
        int moved = 0;
        if (GetFileAttributesW(from.c_str()) == INVALID_FILE_ATTRIBUTES) return 0;
        CreateDirectoryW(to.c_str(), nullptr);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((from + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring src = from + L"\\" + fd.cFileName, dst = to + L"\\" + fd.cFileName;
                bool dst_empty = true;
                WIN32_FILE_ATTRIBUTE_DATA a;
                if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &a)) dst_empty = a.nFileSizeLow == 0 && a.nFileSizeHigh == 0;
                if (dst_empty && MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) ++moved;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(from.c_str());   // only succeeds once it is empty
        return moved;
    };
    std::wstring pd = fgcp::data_dir();
    int files = move_dir(pd.substr(0, pd.find_last_of(L'\\')) + L"\\FaceGate", pd);
    wchar_t lad[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    if (n && n < MAX_PATH) files += move_dir(std::wstring(lad) + L"\\FaceGate", std::wstring(lad) + L"\\WinFace");

    int values = 0;
    bool copied_all = false;
    HKEY from;
    if (RegOpenKeyExW(kMigRoot, kMigOld, 0, KEY_READ | KEY_WOW64_64KEY, &from) == ERROR_SUCCESS) {
        HKEY to;
        if (RegCreateKeyExW(kMigRoot, kMigNew, 0, nullptr, 0, KEY_READ | KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &to, nullptr) == ERROR_SUCCESS) {
            copied_all = true;
            for (DWORD i = 0;; ++i) {
                wchar_t name[256];
                BYTE data[1024];
                DWORD nlen = 256, dlen = sizeof data, type = 0;
                LSTATUS e = RegEnumValueW(from, i, name, &nlen, nullptr, &type, data, &dlen);
                if (e == ERROR_NO_MORE_ITEMS) break;
                if (e != ERROR_SUCCESS) { copied_all = false; break; }
                // the installer pre-creates Enabled=0 for a fresh install; the old setting wins over that default
                if (RegQueryValueExW(to, name, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS && wcscmp(name, L"Enabled") != 0) continue;
                if (RegSetValueExW(to, name, 0, type, data, dlen) == ERROR_SUCCESS) ++values; else copied_all = false;
            }
            RegCloseKey(to);
        }
        RegCloseKey(from);
        // only once every setting is safely in the new key
        if (copied_all) RegDeleteTreeW(kMigRoot, kMigOld), RegDeleteKeyExW(kMigRoot, kMigOld, KEY_WOW64_64KEY, 0);
        else fgcp::log_event(L"migrate: settings could not all be copied - the old FaceGate key was kept");
    }
    char b[160];
    snprintf(b, sizeof b, "{\"t\":\"done\",\"ok\":true,\"files\":%d,\"settings\":%d}", files, values);
    say(("moved " + std::to_string(files) + " file(s) and " + std::to_string(values) + " setting(s) from FaceGate to WinFace").c_str(), b);
    return 0;
}

// ---------- lockout: the sign-in events task, reset ----------
// Runs as SYSTEM from the "WinFace sign-in events" task on every sign-in / unlock. If face unlock handed Windows the
// password moments ago it was a face unlock; otherwise the PIN or password was used - which is what the PIN rules
// (after a restart, after 48 h, after failed attempts) wait for.
static int auth_event() {
    auto s = fgcp::LockState::load();
    ULONGLONG now = fgcp::filetime_now();
    bool by_face = s.last_face_serve != 0 && now - s.last_face_serve < 120ULL * 10000000ULL;
    fgcp::LockState::set_qword(L"LastUnlock", now);
    if (!by_face) {
        fgcp::LockState::set_qword(L"LastStrongAuth", now);
        fgcp::LockState::set_dword(L"Fails", 0);
    }
    fgcp::log_event(L"sign-in event: %s", by_face ? L"face unlock" : L"PIN / password - face unlock available again");
    say(by_face ? "face" : "pin", std::string("{\"t\":\"done\",\"ok\":true,\"by\":\"") + (by_face ? "face" : "pin") + "\"}");
    return 0;
}

static int run_quiet(std::wstring cmd) {
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

// The task definition (the test build also prints it, so its format can be checked without admin rights)
static std::wstring events_task_xml(const std::wstring& exe) {
    return
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <RegistrationInfo><Description>WinFace: tells face unlock when you signed in with your PIN or password "
        L"(for the PIN-after-restart / after-48-hours / after-failed-attempts rules).</Description></RegistrationInfo>\r\n"
        L"  <Triggers>\r\n"
        L"    <LogonTrigger><Enabled>true</Enabled></LogonTrigger>\r\n"
        L"    <SessionStateChangeTrigger><Enabled>true</Enabled><StateChange>SessionUnlock</StateChange></SessionStateChangeTrigger>\r\n"
        L"  </Triggers>\r\n"
        L"  <Principals><Principal id=\"System\"><UserId>S-1-5-18</UserId><RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
        L"  <Settings><MultipleInstancesPolicy>Queue</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
        L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries><ExecutionTimeLimit>PT1M</ExecutionTimeLimit><Priority>5</Priority></Settings>\r\n"
        L"  <Actions Context=\"System\"><Exec><Command>" + exe + L"</Command><Arguments>auth-event</Arguments></Exec></Actions>\r\n"
        L"</Task>\r\n";
}

// Update check: runs WinFaceUpdater.exe as each signed-in user (no admin, no UAC) 3 minutes after sign-in and daily.
static std::wstring update_task_xml(const std::wstring& updater) {
    return L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
           L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
           L"  <RegistrationInfo><Description>WinFace: checks GitHub for a newer WinFace and offers to install it "
           L"(turn off in WinFace > About).</Description></RegistrationInfo>\r\n"
           L"  <Triggers>\r\n"
           L"    <LogonTrigger><Enabled>true</Enabled><Delay>PT3M</Delay></LogonTrigger>\r\n"
           L"    <CalendarTrigger><StartBoundary>2026-01-01T12:00:00</StartBoundary><Enabled>true</Enabled>"
           L"<ScheduleByDay><DaysInterval>1</DaysInterval></ScheduleByDay></CalendarTrigger>\r\n"
           L"  </Triggers>\r\n"
           L"  <Principals><Principal id=\"Users\"><GroupId>S-1-5-32-545</GroupId><RunLevel>LeastPrivilege</RunLevel></Principal></Principals>\r\n"
           L"  <Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
           L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries><StartWhenAvailable>true</StartWhenAvailable>"
           L"<RunOnlyIfNetworkAvailable>true</RunOnlyIfNetworkAvailable><ExecutionTimeLimit>PT2H</ExecutionTimeLimit><Priority>7</Priority></Settings>\r\n"
           L"  <Actions Context=\"Users\"><Exec><Command>" + updater + L"</Command><Arguments>--background</Arguments></Exec></Actions>\r\n"
           L"</Task>\r\n";
}

static bool create_task(const wchar_t* name, const std::wstring& xml) {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring path = std::wstring(tmp) + L"winface-task.xml";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    WORD bom = 0xFEFF;
    WriteFile(h, &bom, 2, &wr, nullptr);
    WriteFile(h, xml.data(), DWORD(xml.size() * sizeof(wchar_t)), &wr, nullptr);
    CloseHandle(h);
    int code = run_quiet(L"schtasks.exe /create /f /tn \"" + std::wstring(name) + L"\" /xml \"" + path + L"\"");
    DeleteFileW(path.c_str());
    return code == 0;
}

static int update_task(const std::wstring& what) {
    const wchar_t* name = L"WinFace update check";
    if (what == L"remove") {
        run_quiet(L"schtasks.exe /delete /f /tn \"" + std::wstring(name) + L"\"");
        say("removed", "{\"t\":\"done\",\"ok\":true}");
        return 0;
    }
    if (!create_task(name, update_task_xml(install_dir() + L"\\WinFaceUpdater.exe"))) return fail("could not create the update-check task", 2);
    say("installed", "{\"t\":\"done\",\"ok\":true}");
    return 0;
}

// install: the SYSTEM task that calls `fgsetup auth-event` on every sign-in and unlock; remove: delete it
static int events_task(const std::wstring& what) {
    const wchar_t* name = L"WinFace sign-in events";
    if (what == L"remove") {
        run_quiet(L"schtasks.exe /delete /f /tn \"" + std::wstring(name) + L"\"");
        set_reg(L"EventsTask", 0);
        say("removed", "{\"t\":\"done\",\"ok\":true}");
        return 0;
    }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring xml = events_task_xml(exe);
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring path = std::wstring(tmp) + L"winface-events.xml";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail("cannot write the task file", 2);
    DWORD wr = 0;
    WORD bom = 0xFEFF;
    WriteFile(h, &bom, 2, &wr, nullptr);
    WriteFile(h, xml.data(), DWORD(xml.size() * sizeof(wchar_t)), &wr, nullptr);
    CloseHandle(h);
    int code = run_quiet(L"schtasks.exe /create /f /tn \"" + std::wstring(name) + L"\" /xml \"" + path + L"\"");
    DeleteFileW(path.c_str());
    if (code != 0) return fail("could not create the sign-in events task", 2);
    set_reg(L"EventsTask", 1);
    // installing needs an administrator who is signed in right now: that counts as a PIN / password sign-in
    ULONGLONG now = fgcp::filetime_now();
    fgcp::LockState::set_qword(L"LastStrongAuth", now);
    fgcp::LockState::set_qword(L"LastUnlock", now);
    say("installed", "{\"t\":\"done\",\"ok\":true}");
    return 0;
}

// the app (administrator, just confirmed by UAC) can clear a lockout
static int unlock_reset() {
    ULONGLONG now = fgcp::filetime_now();
    fgcp::LockState::set_dword(L"Fails", 0);
    fgcp::LockState::set_qword(L"LastStrongAuth", now);
    fgcp::LockState::set_qword(L"LastUnlock", now);
    say("face unlock available again", "{\"t\":\"done\",\"ok\":true}");
    return 0;
}

// ---------- intruder photos ----------
static std::string base64(const std::vector<BYTE>& v) {
    DWORD n = 0;
    CryptBinaryToStringA(v.data(), (DWORD)v.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
    std::string s(n, '\0');
    CryptBinaryToStringA(v.data(), (DWORD)v.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, s.data(), &n);
    s.resize(n);
    return s;
}

static std::string local_time(ULONGLONG ft) {
    FILETIME f{DWORD(ft), DWORD(ft >> 32)}, lf;
    SYSTEMTIME t{};
    FileTimeToLocalFileTime(&f, &lf);
    FileTimeToSystemTime(&lf, &t);
    char b[40];
    snprintf(b, sizeof b, "%04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

static int intruders(const std::wstring& sub, const std::wstring& id) {
    if (sub == L"delete") {
        int n = fgcp::intruder_delete(id.empty() ? L"none" : id);
        say(("deleted " + std::to_string(n)).c_str(), "{\"t\":\"done\",\"ok\":true,\"deleted\":" + std::to_string(n) + "}");
        return 0;
    }
    if (sub == L"get") {
        std::vector<BYTE> jpeg;
        std::string reason;
        ULONGLONG when = 0;
        std::wstring err;
        if (!fgcp::intruder_open(id, jpeg, reason, when, err)) return fail(utf8(err), 2);
        emit("{\"t\":\"photo\",\"id\":" + jstr(id) + ",\"time\":" + jstr(local_time(when)) + ",\"reason\":" + jstr(reason) +
             ",\"jpeg\":\"" + base64(jpeg) + "\"}");
        SecureZeroMemory(jpeg.data(), jpeg.size());
        return 0;
    }
    std::string a = "[";
    for (auto& p : fgcp::intruder_list()) {
        a += (a.size() > 1 ? "," : "") + std::string("{\"id\":") + jstr(p.id) + ",\"time\":" + jstr(local_time(p.when)) + "}";
        if (!g_json) printf("%ls  %s\n", p.id.c_str(), local_time(p.when).c_str());
    }
    if (g_json) emit("{\"t\":\"intruders\",\"list\":" + a + "]}");
    return 0;
}

static int mode(const std::wstring& m) {
    if (m == L"off") { set_reg(L"Enabled", 0); set_reg(L"TestMode", 0); }
    else if (m == L"test") { set_reg(L"Enabled", 1); set_reg(L"Scenarios", 1); set_reg(L"TestMode", 1); }
    else if (m == L"lock") { set_reg(L"Enabled", 1); set_reg(L"Scenarios", 2); set_reg(L"TestMode", 0); }
    else return fail("mode must be off | test | lock", 1);
    say(("mode " + utf8(m)).c_str(), "{\"t\":\"done\",\"ok\":true}");
    return 0;
}

static int set_setting(const std::wstring& name, const std::wstring& val) {
    if (name == L"Camera") {
        if (val.empty() || val == L"auto") { set_reg_sz(L"Camera", L""); say("saved", "{\"t\":\"done\",\"ok\":true}"); return 0; }
        std::wstring v = camera_fragment(val);
        if (!is_hardware_camera(L"\\\\?\\" + v)) return fail("only real cameras can be used (not virtual ones)", 1);
        set_reg_sz(L"Camera", v);
        // pin the exact device when a full device id is given (the app does); confirms a changed camera
        std::wstring full = val;
        std::transform(full.begin(), full.end(), full.begin(), [](wchar_t ch) { return (wchar_t)towlower(ch); });
        if (full.rfind(L"\\\\?\\", 0) == 0) set_reg_sz(L"CameraInstance", camera_instance(full));
        fgcp::LockState::set_string(L"CameraChanged", L"");
    } else if (name == L"SearchMs" || name == L"ChallengeMs" || name == L"MaxFails" || name == L"Strictness" || name == L"Sounds" ||
               name == L"Action" || name == L"FlashCheck" || name == L"PinAfterRestart" || name == L"PinAfterHours" ||
               name == L"ExtraChecks" || name == L"IRFastUnlock") {
        set_reg(name.c_str(), (DWORD)_wtoi(val.c_str()));   // the lock screen clamps every value to a safe range
    } else if (name == L"IntruderPhotos") {
        bool on = _wtoi(val.c_str()) == 1;
        std::wstring err;
        if (on && !fgcp::intruder_key_ensure(err)) return fail("intruder photos need the TPM: " + utf8(err), 2);
        set_reg(L"IntruderPhotos", on ? 1 : 0);
    } else {
        return fail("unknown setting", 1);
    }
    say("saved", "{\"t\":\"done\",\"ok\":true}");
    return 0;
}

static int status() {
    auto c = fgcp::Config::load();
    Profiles p;
    load_profiles(fgcp::data_dir() + L"\\profiles.bin", p);
    bool pw = GetFileAttributesW((fgcp::data_dir() + L"\\secret.tpm").c_str()) != INVALID_FILE_ATTRIBUTES;
    const char* m = !c.enabled ? "off" : (c.scenarios & 2) ? "lock" : "test";
    auto ls = fgcp::LockState::load();
    std::wstring lock = fgcp::lockout_reason(c, ls, fgcp::filetime_now(), fgcp::boot_filetime());
    if (g_json) {
        std::string faces = "[";
        for (auto& [n, t] : p) faces += (faces.size() > 1 ? "," : "") + std::string("{\"name\":") + jstr(n) + ",\"captures\":" + std::to_string(t.size()) + "}";
        char b[700];
        snprintf(b, sizeof b, "{\"t\":\"status\",\"mode\":\"%s\",\"linked\":%s,\"password\":%s,\"camera\":%s,\"search_ms\":%lu,"
                 "\"challenge_ms\":%lu,\"max_fails\":%lu,\"strictness\":%lu,\"sounds\":%s,\"action\":%s,\"flash\":%lu,"
                 "\"pin_after_restart\":%s,\"pin_after_hours\":%lu,\"intruder_photos\":%s,\"events_task\":%s,\"camera_pinned\":%s,"
                 "\"fails\":%lu,\"intruders\":%zu,\"extra_checks\":%lu,\"ir_fast_unlock\":%s,",
                 m, c.user_sid.empty() ? "false" : "true", pw ? "true" : "false", jstr(c.camera).c_str(), c.search_ms,
                 c.challenge_ms, c.max_fails, c.strictness, c.sounds ? "true" : "false", c.action ? "true" : "false", c.flash,
                 c.pin_after_restart ? "true" : "false", c.pin_after_hours, c.intruder_photos ? "true" : "false",
                 c.events_task ? "true" : "false", c.camera_instance.empty() ? "false" : "true", ls.fails, fgcp::intruder_list().size(),
                 c.extra_checks, c.ir_fast_unlock ? "true" : "false");
        emit(std::string(b) + "\"locked\":" + jstr(lock) + ",\"camera_changed\":" + jstr(ls.camera_changed) + ",\"faces\":" + faces + "]}");
    } else {
        printf("mode: %s  faces: %zu/%zu  password: %s  camera: %ls\n", m, p.size(), kMaxProfiles, pw ? "saved" : "none", c.camera.c_str());
        printf("search %lu ms, head turn %lu ms, max fails %lu, strictness %lu, sounds %d\n", c.search_ms, c.challenge_ms,
               c.max_fails, c.strictness, c.sounds);
    }
    return 0;
}

static int cameras() {
    std::string a = "[";
    for (auto& c : list_cameras()) {
        a += (a.size() > 1 ? "," : "") + std::string("{\"name\":") + jstr(c.name) + ",\"id\":" + jstr(c.symlink) +
             ",\"usable\":" + (c.hardware ? "true" : "false") + ",\"infrared\":" + (c.infrared ? "true" : "false") + "}";
        if (!g_json) {
            const char* tag = !c.hardware ? "[virtual]" : c.infrared ? "[IR]     " : "[usable] ";
            printf("%s %ls\n   %ls\n", tag, c.name.c_str(), c.symlink.c_str());
        }
    }
    if (g_json) emit("{\"t\":\"cameras\",\"list\":" + a + "]}");
    return 0;
}

// full face check exactly like the lock screen, but it never signs anyone in
static int test() {
    auto cfg = fgcp::Config::load();
    Profiles profiles;
    if (!load_profiles(fgcp::data_dir() + L"\\profiles.bin", profiles)) return fail("no faces added yet", 1);
    Ort::InitApi();
    const double t0 = now_ms();
    Engine3 e(install_dir() + L"\\models");
    Camera cam(cfg.camera);
    if (!cam.open()) return fail("camera: " + cam.error(), 2);
    emit_camera(cam);
    Params prm;
    prm.match = cfg.match_threshold();
    prm.search_timeout_ms = cfg.search_ms;
    prm.challenge_timeout_ms = cfg.challenge_ms;
    prm.infrared = cam.info().infrared;
    prm.ir_fast_unlock = cfg.ir_fast_unlock;
    prm.action = !prm.infrared && cfg.action;
    prm.flash_mode = prm.infrared ? 0 : (int)cfg.flash;
    Engine eng(e.rec, prm.infrared ? nullptr : &e.tex, profiles, prm);
    eng.reset(now_ms());
    Image frame;
    uint64_t seq = 0;
    double ts = 0, t_last = 0, flash_sent = 0;
    const char* names[] = {"search", "challenge", "unlock", "fail"};
    for (;;) {
        if (!cam.next(frame, seq, ts, 1000)) { cam.close(); return fail("camera stopped", 2); }
        std::vector<Face> faces;
        if (auto f = e.mesh.process(frame)) faces.push_back(*f);
        const Status& st = eng.step(frame, faces, now_ms(), ts);
        bool end = st.state == State::Unlock || st.state == State::Fail;
        if (g_json && st.stage == kStageFlash && st.flash_t0 != flash_sent) {
            // the app shows the colours on its own timer: the timeline relative to now
            flash_sent = st.flash_t0;
            char b[160];
            snprintf(b, sizeof b, "{\"t\":\"flash\",\"start_in\":%.0f,\"base\":%.0f,\"on\":%.0f,\"gap\":%.0f,\"c1\":\"#%06X\",\"c2\":\"#%06X\"}",
                     st.flash_t0 - now_ms(), kFlashBase, kFlashOn, kFlashGap, st.flash_rgb[0], st.flash_rgb[1]);
            emit(b);
        }
        if (g_json && (end || now_ms() - t_last > 50)) {
            t_last = now_ms();
            char b[400];
            snprintf(b, sizeof b, "{\"t\":\"frame\",\"state\":\"%s\",\"hint\":%s,\"progress\":%.2f,\"direction\":%d,\"score\":%.2f,\"texture\":%.2f,"
                     "\"stage\":%d,\"action\":%d,\"mesh\":",
                     names[(int)st.state], jstr(st.hint).c_str(), st.progress, st.state == State::Challenge ? st.direction : 0,
                     st.score, st.texture, st.state == State::Challenge ? st.stage : 0, st.stage == kStageAction ? st.action : 0);
            emit(std::string(b) + (faces.empty() ? "[]" : mesh_json(faces[0])) + "}");
        }
        if (end) {
            cam.close();
            char b[160];
            snprintf(b, sizeof b, "{\"t\":\"done\",\"ok\":%s,\"ms\":%.0f,\"camera_ms\":%.0f,", st.state == State::Unlock ? "true" : "false",
                     now_ms() - t0, cam.open_ms());
            std::string line = std::string(b) + "\"reason\":" + jstr(st.reason) + ",\"flash\":" + jstr(st.flash_report) + "}";
            std::string human = std::string(st.state == State::Unlock ? "PASS: " : "FAIL: ") + st.reason +
                                (st.flash_report.empty() || st.state == State::Unlock ? "" : " [" + st.flash_report + "]");
            say(human.c_str(), line);
            return st.state == State::Unlock ? 0 : 1;
        }
    }
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--json") g_json = true; else args.push_back(a);
    }
    std::wstring cmd = args.empty() ? L"" : args[0];
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : std::wstring(); };
    auto narrow = [](const std::wstring& w) { return utf8(w); };
    try {
        if (cmd == L"status") return status();
        if (cmd == L"cameras") return cameras();
        if (cmd == L"verify") return verify();
#ifdef WINFACE_MIGRATE_TEST
        if (cmd == L"migrate") return migrate();
        if (cmd == L"events-xml") {   // test build only: print the task definition
            wchar_t exe[MAX_PATH];
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            fputs(utf8(events_task_xml(exe)).c_str(), stdout);
            return 0;
        }
        if (cmd == L"update-xml") {   // test build only
            fputs(utf8(update_task_xml(install_dir() + L"\\WinFaceUpdater.exe")).c_str(), stdout);
            return 0;
        }
#endif
        if (!is_admin()) return fail("run as administrator", 5);
        if (cmd == L"enroll" && args.size() > 1) return enroll(narrow(arg(1)));
        if (cmd == L"remove" && args.size() > 1) return remove_profile(narrow(arg(1)));
        if (cmd == L"password") return password(arg(1) == L"--stdin");
        if (cmd == L"mode" && args.size() > 1) return mode(arg(1));
        if (cmd == L"set" && args.size() > 2) return set_setting(arg(1), arg(2));
        if (cmd == L"test") return test();
        if (cmd == L"erase") return erase();
        if (cmd == L"auth-event") return auth_event();
        if (cmd == L"events-task") return events_task(arg(1));
        if (cmd == L"update-task") return update_task(arg(1));
        if (cmd == L"unlock-reset") return unlock_reset();
        if (cmd == L"intruders") return intruders(arg(1), arg(2));
        if (cmd == L"migrate") return migrate();
        if (cmd == L"tpm-cleanup") return tpm_cleanup(arg(1) == L"all");
    } catch (const std::exception& e) {
        return fail(e.what(), 3);
    }
    printf("usage: fgsetup status|cameras|verify|enroll <name>|remove <name>|password [--stdin]|mode off|test|lock|"
           "set <Setting> <value>|test|erase   [--json]\n");
    return 1;
}
