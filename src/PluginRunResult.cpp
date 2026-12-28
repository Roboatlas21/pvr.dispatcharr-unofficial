#include "PluginRunResult.h"

#include "JsonFieldUtil.h"

#include <nlohmann/json.hpp>

#include <utility>

namespace dispatcharr
{

bool UnwrapPluginRunResult(nlohmann::json&& response, const char* pluginLabel, nlohmann::json& resultOut,
                           std::string& error, const std::string& proxySecret)
{
  // The wire form can hide the credential behind JSON escapes. Drop the decoded field
  // to use the caller's normal fallback, without copying or walking a whole manifest.
  if (!proxySecret.empty())
  {
    const auto redact = [&](nlohmann::json& object)
    {
      for (const auto* name : {"error", "message"})
      {
        auto field = object.find(name);
        if (field != object.end() && field->is_string() &&
            field->get_ref<const std::string&>().find(proxySecret) != std::string::npos)
          object.erase(field);
      }
    };
    redact(response);
    auto result = response.find("result");
    if (result != response.end())
      redact(*result);
  }
  const bool success = FieldOr(response, "success", false);
  if (!success)
    error = FieldOr<std::string>(response, "error", std::string(pluginLabel) + " plugin call did not succeed");
  const auto it = response.is_object() ? response.find("result") : response.end();
  if (it != response.end() && (success || it->is_object()))
    resultOut = std::move(*it);
  else
    resultOut = nlohmann::json();
  if (!success)
    return false;
  if (FieldOr<std::string>(resultOut, "status", "") != "ok")
  {
    error = FieldOr<std::string>(resultOut, "message", std::string(pluginLabel) + " plugin returned an error");
    return false;
  }
  return true;
}

bool IsPluginRunErrorEnvelope(const nlohmann::json& body)
{
  if (!body.is_object())
    return false;
  const auto success = body.find("success");
  const auto result = body.find("result");
  return success != body.end() && success->is_boolean() && !success->get<bool>() && result != body.end() &&
         result->is_object();
}

nlohmann::json PluginActionBody(const std::string& action, nlohmann::json params)
{
  return {{"action", action}, {"params", std::move(params)}};
}

} // namespace dispatcharr
