#include "BwaiNames.h"

#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(lib, "version.lib")

namespace scai
{
namespace bwai
{
namespace
{
// BWAI's debug opcode prints a local notification and need not produce a
// ReceiveText event. Only use the classic 1.16.1 ordinary display lines.
// Never touch player slots, network messages, the input or status lines.
char* classicLines()
{
  const HMODULE exe = GetModuleHandleW(nullptr);
  if (!exe || exe != GetModuleHandleW(L"StarCraft.exe")) return nullptr;
  wchar_t path[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(exe, path, MAX_PATH);
  if (!n || n >= MAX_PATH) return nullptr;
  DWORD unused = 0;
  const DWORD size = GetFileVersionInfoSizeW(path, &unused);
  if (!size) return nullptr;
  std::vector<char> data(size);
  void* info = nullptr;
  UINT len = 0;
  if (!GetFileVersionInfoW(path, 0, size, data.data()) ||
      !VerQueryValueW(data.data(), L"\\", &info, &len) || len < sizeof(VS_FIXEDFILEINFO))
    return nullptr;
  const auto& version = *static_cast<const VS_FIXEDFILEINFO*>(info);
  if (version.dwFileVersionMS != MAKELONG(16, 1) || HIWORD(version.dwFileVersionLS) != 1)
    return nullptr;

  // Display Text (https://www.scrmaps.com/tutorials/reference/offsets).
  // Restrict access to existing writable UI data in our own game module.
  char* lines = reinterpret_cast<char*>(exe) + (0x640B60 - 0x400000);
  MEMORY_BASIC_INFORMATION page = {};
  if (!VirtualQuery(lines, &page, sizeof(page)) || page.AllocationBase != exe ||
      page.State != MEM_COMMIT || page.Type != MEM_IMAGE ||
      (page.Protect != PAGE_READWRITE && page.Protect != PAGE_WRITECOPY) ||
      lines + Opening::lineCount * Opening::lineBytes > static_cast<char*>(page.BaseAddress) + page.RegionSize)
    return nullptr;
  return lines;
}

std::string plain(const std::string& text)
{
  std::string out;
  for (unsigned char c : text)
  {
    if (c < 32 || (c == ' ' && (out.empty() || out.back() == ' '))) continue;
    out.push_back(static_cast<char>(c));
  }
  if (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string lower(std::string s)
{
  for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return s;
}

// BWAI packages use both "v3.43a" and bare "3.5". Keep letter suffixes
// and dotted builds verbatim, excluding the author and activation text.
size_t versionStart(const std::string& s)
{
  for (size_t i = 1; i < s.size(); ++i)
  {
    if (s[i-1] != ' ') continue;
    if (s.compare(i, 3, "by ") == 0) break;
    const size_t digit = (s[i] == 'v' || s[i] == 'V') ? i+1 : i;
    if (digit < s.size() && s[digit] >= '0' && s[digit] <= '9') return i;
  }
  return std::string::npos;
}

std::string versionLabel(const std::string& intro, size_t start)
{
  if (start == std::string::npos) return {};
  if (intro[start] == 'v' || intro[start] == 'V') ++start;
  const size_t end = intro.find_first_not_of("0123456789.abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-", start);
  return "v" + intro.substr(start, end - start);
}
}

std::string Identity::displayName() const
{
  const char* faction = race == "P" ? "Protoss" : race == "T" ? "Terran" : race == "Z" ? "Zerg" : "Unknown";
  return name + (aiVersion.empty() ? "" : " " + aiVersion) + "(" + faction + ")";
}

void Opening::begin()
{
  lines_ = classicLines();
  intros_.clear();
  loadIntros("aiscript.bin");
  loadIntros("Libs/aiscript.bin");
  loadIntros("bwscript.bin");
  loadIntros("Libs/bwscript.bin");
}

void Opening::loadIntros(const char* file)
{
  // These are candidate strings only. A script in the package is never
  // assigned to a slot without an actual announcement from that computer.
  FILE* f = std::fopen(file, "rb");
  if (!f) return;
  std::vector<unsigned char> data(65536);
  const size_t size = std::fread(data.data(), 1, data.size(), f);
  std::fclose(f);
  if (size < 8) return;
  unsigned int end = 0;
  std::memcpy(&end, data.data(), 4);
  if (end > size) return;
  for (size_t i = 4; i+4 < end; ++i)
  {
    if (data[i] != 0x27) continue; // debug(next, zero-terminated text)
    const size_t next = data[i+1] + 256u * data[i+2];
    if (next <= i+4 || next > end || next-i > 150 || data[next-1] != 0) continue;
    const std::string msg(data.begin()+i+3, data.begin()+next-1);
    if (msg.find('\0') == std::string::npos) intros_.insert(lower(plain(msg)));
  }
}

bool Opening::identify(Identity& player, const std::string& message) const
{
  if (!player.computer || !player.aiIntro.empty() || message.size() >= lineBytes) return false;
  std::string intro = plain(message);
  if (intro.empty() || intro.find(':') != std::string::npos ||
      std::any_of(intro.begin(), intro.end(), [](unsigned char c) { return c > 126; })) return false;
  const auto folded = lower(intro);
  const bool known = intros_.count(folded) != 0;
  const size_t version = versionStart(folded);
  std::string title = plain(intro.substr(0, std::min(version, folded.find(" by "))));
  std::string race;
  for (const auto& word : { "terran", "protoss", "zerg" })
  {
    const auto pos = folded.find(word);
    if (pos == std::string::npos) continue;
    const size_t end = pos + std::strlen(word);
    if (end < folded.size() && folded[end] != ' ') continue;
    race = *word == 't' ? "T" : *word == 'p' ? "P" : "Z";
    if (pos > 0 && pos < title.size()) title = plain(title.substr(0, pos));
    break;
  }
  if (title.size() >= 3 && title[title.size()-2] == ' ' && std::strchr("TPZ", title.back()))
  {
    race = title.back();
    title.resize(title.size()-2);
  }
  if (title.size() > 2 && title.compare(title.size()-2, 2, "'s") == 0) title.resize(title.size()-2);
  if (title.empty() || title.size() > 48 || title == player.originalName) return false;
  if (!race.empty() && player.race != "U" && race != player.race) return false;
  // Some installs have only the MPQ. Accept the usual versioned BWAI
  // greeting, plus the short forms of the common BWAI 3.1 families.
  if (!known)
  {
    if (race.empty()) return false;
    const auto family = lower(title);
    if (version == std::string::npos)
    {
      if (family != "myk" && family != "unleaded" && family != "rocky ii" &&
          family != "taranok" && family != "accel") return false;
      const std::string faction = race == "P" ? "protoss" : race == "T" ? "terran" : "zerg";
      if (folded != family + " " + faction && folded != family + faction) return false;
    }
    else if (folded[version] != 'v' && folded.find('.', version) == std::string::npos)
      return false;
  }
  player.aiIntro = intro;
  player.aiVersion = versionLabel(intro, version);
  player.name = title;
  if (player.race == "U" && !race.empty()) player.race = race;
  return true;
}

bool Opening::readLine(int index, std::string& sender, std::string& message) const
{
  if (!lines_ || index < 0 || index >= lineCount) return false;
  const char* line = lines_ + lineBytes * index;
  const size_t length = strnlen(line, lineBytes);
  if (!length || length == lineBytes) return false;
  const std::string text = plain(std::string(line, length));
  const size_t split = text.find(':');
  if (split == std::string::npos || !split) return false;
  sender = plain(text.substr(0, split));
  message = plain(text.substr(split+1));
  return !message.empty();
}

void Opening::showName(int index, const Identity& player) const
{
  std::string from, message;
  if (!player.computer || !readLine(index, from, message) ||
      from != player.originalName || message != player.aiIntro) return;
  char* line = lines_ + index * lineBytes;
  std::string label;
  // The version is already in the label. Keep the colour and author credit.
  for (int i = 0; i < lineBytes && line[i] && static_cast<unsigned char>(line[i]) < 32; ++i)
    label.push_back(line[i]);
  label += player.displayName();
  const auto author = lower(message).find(" by ");
  if (author != std::string::npos) label += "\x02" + message.substr(author);
  if (label.size() < lineBytes) std::memcpy(line, label.c_str(), label.size()+1);
}
}
}
