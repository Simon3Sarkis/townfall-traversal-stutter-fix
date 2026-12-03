// ============================================================================
//  ue5.cpp - Glidepath's Unreal Engine module: the game's Engine.ini
// ----------------------------------------------------------------------------
//  Unreal reads console variables from the player's Engine.ini
//  (%LOCALAPPDATA%\<Project>\Saved\Config\Windows\Engine.ini, [SystemSettings])
//  early in startup. Some games delete or rewrite that file when they exit
//  (STAR WARS Galactic Racer does), so a hand-edited Engine.ini lasts one
//  launch. Glidepath writes it at every launch instead, from DllMain - before
//  the engine has read any config - so it also works on a first boot.
//
//  glidepath.ini:
//    [UE]
//    Enabled = 1
//    ConfigFolder = StarWarsGalacticRacer   ; the folder under %LOCALAPPDATA%
//    [UE.SystemSettings]
//    r.Some.CVar = 1                         ; one per line, as in Engine.ini
//
//  Only those keys are touched: every other line of the game's Engine.ini is
//  kept as it was, and a read-only file stays read-only. Runs under the
//  loader lock, so it sticks to kernel32 and the CRT (no LoadLibrary, no
//  shell32).
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static const char* MARK = "; --- written by Glidepath at each launch (glidepath.ini [UE.SystemSettings]) ---";
// Since 0.2.1 the block also has an end, so the whole block is replaced at each
// launch: a setting taken out of glidepath.ini leaves Engine.ini too. (Before,
// only keys still in glidepath.ini were replaced, and a removed one stayed -
// which kept a crashing setting in Townfall's Engine.ini after its removal.)
static const char* MARK_END = "; --- end of Glidepath's settings ---";

static void Trim(char* s)
{
    char* b = s;
    while (*b == ' ' || *b == '\t') ++b;
    if (b != s) memmove(s, b, strlen(b) + 1);
    for (char* e = s + strlen(s); e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'); ) *--e = 0;
}

// The key of an "a.b = c" line (trimmed, in `out`); false for comments, sections, blanks.
static bool KeyOf(const char* line, char* out, size_t n)
{
    while (*line == ' ' || *line == '\t') ++line;
    if (!*line || *line == ';' || *line == '#' || *line == '[') return false;
    const char* eq = strchr(line, '=');
    if (!eq) return false;
    size_t len = (size_t)(eq - line);
    if (len >= n) len = n - 1;
    memcpy(out, line, len); out[len] = 0;
    Trim(out);
    return out[0] != 0;
}

static bool MakeDirs(const char* path)   // every folder of `path` (a folder), like mkdir -p
{
    char p[MAX_PATH];
    strncpy_s(p, sizeof(p), path, _TRUNCATE);
    for (char* c = p + 3; *c; ++c)
        if (*c == '\\') { *c = 0; CreateDirectoryA(p, NULL); *c = '\\'; }
    return CreateDirectoryA(p, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

struct Setting { char key[160]; char val[160]; };

void UeApplyEngineIni(const char* glideIni, char* summary, size_t summaryN)
{
    summary[0] = 0;
    if (!GetPrivateProfileIntA("UE", "Enabled", 1, glideIni))
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: off ([UE] Enabled = 0)"); return; }

    char folder[128] = "";
    GetPrivateProfileStringA("UE", "ConfigFolder", "", folder, sizeof(folder), glideIni);
    Trim(folder);
    if (!folder[0])
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: no [UE] ConfigFolder in glidepath.ini - Engine.ini not written"); return; }

    // [UE.SystemSettings]: the settings to write
    static char sec[32768];
    static Setting set[256];
    int nSet = 0;
    DWORD len = GetPrivateProfileSectionA("UE.SystemSettings", sec, sizeof(sec), glideIni);
    for (char* p = sec; len && *p && nSet < 256; p += strlen(p) + 1)
    {
        char key[160];
        if (!KeyOf(p, key, sizeof(key))) continue;
        const char* eq = strchr(p, '=');
        Setting& s = set[nSet];
        strncpy_s(s.key, sizeof(s.key), key, _TRUNCATE);
        strncpy_s(s.val, sizeof(s.val), eq + 1, _TRUNCATE);
        Trim(s.val);
        // a later line for the same key replaces an earlier one
        int i = 0;
        while (i < nSet && _stricmp(set[i].key, s.key)) ++i;
        if (i < nSet) set[i] = s; else ++nSet;
    }
    if (!nSet)
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: [UE.SystemSettings] is empty - Engine.ini not written"); return; }

    // GLIDEPATH: a ConfigFolder starting with "." is relative to the exe's folder, for
    // games that keep Saved beside the game (Lies of P: ConfigFolder = ..\..)
    char local[MAX_PATH] = "";
    if (folder[0] == '.')
    {
        DWORD n = GetModuleFileNameA(NULL, local, MAX_PATH);
        char* slash = n && n < MAX_PATH ? strrchr(local, '\\') : NULL;
        if (!slash) { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't find the game's folder - Engine.ini not written"); return; }
        *slash = 0;
    }
    else if (!GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH))
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: LOCALAPPDATA not set - Engine.ini not written"); return; }

    // UE5 uses Saved\Config\Windows, UE4 Saved\Config\WindowsNoEditor
    char dir[MAX_PATH], raw[MAX_PATH];
    _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s\\%s\\Saved\\Config\\WindowsNoEditor", local, folder);
    if (!GetFullPathNameA(raw, MAX_PATH, dir, NULL)) strcpy_s(dir, sizeof(dir), raw);   // folds the ..\ parts
    // Neither folder there yet (a game never started): UE4 if its paks are WindowsNoEditor
    // ones (Stellar Blade has no Saved\Config before its first launch).
    bool ue4Paks = false;
    {
        char exe[MAX_PATH], pat[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
        char* sl = n && n < MAX_PATH ? strrchr(exe, '\\') : NULL;
        if (sl)
        {
            *sl = 0;
            _snprintf_s(pat, sizeof(pat), _TRUNCATE, "%s\\..\\..\\Content\\Paks\\*-WindowsNoEditor.*", exe);
            WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
            if (h != INVALID_HANDLE_VALUE) { ue4Paks = true; FindClose(h); }
        }
    }
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES && !ue4Paks)
    {
        _snprintf_s(raw, sizeof(raw), _TRUNCATE, "%s\\%s\\Saved\\Config\\Windows", local, folder);
        if (!GetFullPathNameA(raw, MAX_PATH, dir, NULL)) strcpy_s(dir, sizeof(dir), raw);
    }
    if (!MakeDirs(dir))
    { _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't create %s (error %lu)", dir, GetLastError()); return; }

    char path[MAX_PATH], tmp[MAX_PATH];
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\Engine.ini", dir);
    _snprintf_s(tmp, sizeof(tmp), _TRUNCATE, "%s\\Engine.ini.glidepath.tmp", dir);

    // the existing file, if any
    char* old = NULL; long oldN = 0;
    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") == 0 && f)
    {
        fseek(f, 0, SEEK_END); oldN = ftell(f); fseek(f, 0, SEEK_SET);
        if (oldN > 0 && oldN < 16 * 1024 * 1024 && (old = (char*)malloc(oldN + 1)))
        { oldN = (long)fread(old, 1, oldN, f); old[oldN] = 0; }
        else oldN = 0;
        fclose(f);
    }

    FILE* o = NULL;
    if (fopen_s(&o, tmp, "wb") || !o)
    { free(old); _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't write %s", tmp); return; }

    auto writeBlock = [&]() {
        fprintf(o, "%s\r\n", MARK);
        for (int i = 0; i < nSet; ++i) fprintf(o, "%s=%s\r\n", set[i].key, set[i].val);
        fprintf(o, "%s\r\n", MARK_END);
    };

    bool inSys = false, wrote = false, inOurBlock = false;
    bool hasEnd = old && strstr(old, MARK_END) != NULL;   // a block written by 0.2.1 or later
    int kept = 0, replaced = 0, dropped = 0;
    if (old)
    {
        char* save = NULL;
        for (char* line = strtok_s(old, "\n", &save); line; line = strtok_s(NULL, "\n", &save))
        {
            char t[1024];
            strncpy_s(t, sizeof(t), line, _TRUNCATE);
            Trim(t);
            if (inOurBlock)
            {
                // last launch's block, start to end, is replaced as a whole
                if (strcmp(t, MARK_END) == 0) inOurBlock = false;
                else if (t[0] != '[') { char k[160]; if (KeyOf(t, k, sizeof(k))) ++dropped; continue; }
                else inOurBlock = false;   // a cut-off block: carry on with the section
                if (!inOurBlock && t[0] != '[') continue;
            }
            if (t[0] == '[')
            {
                inSys = _stricmp(t, "[SystemSettings]") == 0;
                fprintf(o, "%s\r\n", t);
                if (inSys && !wrote) { writeBlock(); wrote = true; }
                continue;
            }
            if (inSys)
            {
                if (strcmp(t, MARK) == 0) { if (hasEnd) inOurBlock = true; continue; }   // our previous block
                if (strcmp(t, MARK_END) == 0) continue;
                char key[160];
                if (KeyOf(t, key, sizeof(key)))
                {
                    bool ours = false;
                    for (int i = 0; i < nSet && !ours; ++i) ours = _stricmp(set[i].key, key) == 0;
                    if (ours) { ++replaced; continue; }   // written above with Glidepath's value
                    ++kept;
                }
            }
            fprintf(o, "%s\r\n", t);
        }
    }
    if (!wrote)
    {
        fprintf(o, "%s[SystemSettings]\r\n", oldN ? "\r\n" : "");
        writeBlock();
    }
    fclose(o);
    free(old);

    // replace, keeping a read-only file read-only
    DWORD attr = GetFileAttributesA(path);
    bool ro = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY);
    if (ro) SetFileAttributesA(path, attr & ~FILE_ATTRIBUTE_READONLY);
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DWORD e = GetLastError();
        if (ro) SetFileAttributesA(path, attr);
        DeleteFileA(tmp);
        _snprintf_s(summary, summaryN, _TRUNCATE, "UE: can't replace %s (error %lu)", path, e);
        return;
    }
    if (ro) SetFileAttributesA(path, GetFileAttributesA(path) | FILE_ATTRIBUTE_READONLY);

    _snprintf_s(summary, summaryN, _TRUNCATE,
                "UE: %d setting%s written to %s [SystemSettings]%s (%d of the game's own lines kept, %d replaced, %d old Glidepath lines removed)%s",
                nSet, nSet == 1 ? "" : "s", path, oldN ? "" : " (new file)", kept, replaced, dropped, ro ? ", still read-only" : "");
}
