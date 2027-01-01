#pragma once

#include "DispatcharrTypes.h"
#include "JsonFieldUtil.h"
#include "UrlEncode.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <utility>

namespace dispatcharr
{
// Only the signed-in user's XC password may appear in an Xtream URL. A failed or
// malformed profile is different from an account without an XC password.
inline bool XtreamCredentials(const nlohmann::json& profile, std::string& name, std::string& secret)
{
  name.clear();
  secret.clear();
  const auto& user = FieldRefOrNull(profile, "username");
  const auto& properties = FieldRefOrNull(profile, "custom_properties");
  if (!user.is_string() || user.get_ref<const std::string&>().empty() ||
      (!properties.is_null() && !properties.is_object()))
    return false;
  const auto& password = FieldRefOrNull(properties, "xc_password");
  if (password.is_null())
    return true;
  if (!password.is_string())
    return false;
  if (user.get_ref<const std::string&>().size() > 1024 || password.get_ref<const std::string&>().size() > 1024)
    return false;
  name = user.get_ref<const std::string&>();
  secret = password.get_ref<const std::string&>();
  return true;
}

inline std::string XtreamLivePath(const nlohmann::json& profile, int channelId)
{
  // Each credential must survive nginx and Django decoding as a single path component.
  const auto safe = [](const std::string& field)
  {
    return !field.empty() && field != "." && field != ".." &&
           std::none_of(field.begin(), field.end(),
                        [](unsigned char c) { return c == '/' || c == '\\' || c < 32 || c == 127; });
  };
  std::string name, secret;
  if (channelId <= 0 || !XtreamCredentials(profile, name, secret) || !safe(name) || !safe(secret))
    return {};
  return "/live/" + UrlEncode(name) + "/" + UrlEncode(secret) + "/" + std::to_string(channelId) + ".ts";
}

inline bool XtreamGuideQuery(const nlohmann::json& profile, std::string& query)
{
  query.clear();
  std::string name, secret;
  if (!XtreamCredentials(profile, name, secret))
    return false;
  if (!secret.empty())
    query = "username=" + UrlEncode(name) + "&password=" + UrlEncode(secret);
  return true;
}

// Whole numbers are preserved by Dispatcharr. For fractional or absent numbers,
// get_live_streams supplies the authoritative mapping, including overrides.
inline bool NeedsXtreamMapping(const Channel& ch)
{
  return !ch.hasChannelNumber || std::trunc(ch.channelNumber) != ch.channelNumber;
}

using XtreamGuideIds = std::map<std::string, int>;

inline bool ParseXtreamGuideIds(const nlohmann::json& rows, XtreamGuideIds& out)
{
  if (!rows.is_array() || rows.empty())
    return false;
  XtreamGuideIds ids;
  std::set<int> seen;
  for (const auto& row : rows)
  {
    const int id = FieldOr(row, "stream_id", 0);
    const auto key = FieldOr<std::string>(row, "epg_channel_id", "");
    if (!FieldRefOrNull(row, "stream_id").is_number_integer() || id <= 0 || key.empty() || !seen.insert(id).second ||
        !ids.emplace(key, id).second)
      return false;
  }
  out.swap(ids);
  return true;
}

// Translate in a separate map so a new key cannot overwrite another source key.
// Never serve an unknown XC number as if it were a native channel number.
template <typename Guide>
bool RemapXtreamGuide(Guide& guide, const XtreamGuideIds& ids, const std::map<int, std::string>& nativeKeys)
{
  Guide mapped;
  for (auto& item : guide)
  {
    const auto xc = ids.find(item.first);
    if (xc == ids.end())
      return false;
    const auto native = nativeKeys.find(xc->second);
    if (native == nativeKeys.end())
      continue;
    if (native->second.empty() || !mapped.emplace(native->second, std::move(item.second)).second)
      return false;
  }
  if (mapped.empty() && !guide.empty())
    return false;
  guide.swap(mapped);
  return true;
}
} // namespace dispatcharr
