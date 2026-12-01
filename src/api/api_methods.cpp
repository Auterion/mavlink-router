#include "api_methods.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "common/log.h"
#include "git_version.h"
#include "mainloop.h"
#include "nlohmann/json.hpp"

using json = nlohmann::json;

namespace {

/**
 * Convert filters to a JSON object with one array per list, named like the struct fields,
 * e.g. {"allow_msg_id_out": [0, 33], "block_msg_id_out": [], ...}
 */
json filters_to_json(const MsgIdFilters &filters)
{
    return json{
        {"allow_msg_id_out", filters.allow_msg_id_out},
        {"block_msg_id_out", filters.block_msg_id_out},
        {"allow_msg_id_in", filters.allow_msg_id_in},
        {"block_msg_id_in", filters.block_msg_id_in},
    };
}

/**
 * Convert a JSON object with all the lists, as made by filters_to_json(), back to filters.
 */
MsgIdFilters filters_from_json(const json &object)
{
    MsgIdFilters filters;

    filters.allow_msg_id_out = object.at("allow_msg_id_out").get<std::vector<uint32_t>>();
    filters.block_msg_id_out = object.at("block_msg_id_out").get<std::vector<uint32_t>>();
    filters.allow_msg_id_in = object.at("allow_msg_id_in").get<std::vector<uint32_t>>();
    filters.block_msg_id_in = object.at("block_msg_id_in").get<std::vector<uint32_t>>();

    return filters;
}

/**
 * Get the endpoints state.
 *
 * @param params JSON object containing the following request parameters:
 *      - endpoint_names: optional array of endpoint names to filter the results. If omitted, all endpoints are returned.
 * @return JSON object containing the state of all endpoints.
 */
json get_endpoints(const json &params)
{
    // Param validation and handling
    if (params.contains("endpoint_names") && !params["endpoint_names"].is_array()) {
        throw ApiError{ApiServerErrorCode::InvalidParams,
                       "Invalid 'endpoint_names' parameter: must be an array"};
    }

    json endpoints = json::array();
    std::vector<std::string> filter_endpoints;

    if (params.contains("endpoint_names") && params["endpoint_names"].is_array()) {
        for (const auto &endpoint_name : params["endpoint_names"]) {
            if (endpoint_name.is_string()) {
                filter_endpoints.push_back(endpoint_name.get<std::string>());
            }
        }
    }

    for (const auto &e : Mainloop::get_instance().get_endpoints()) {
        if (!filter_endpoints.empty()
            && std::find(filter_endpoints.begin(), filter_endpoints.end(), e->get_name())
                == filter_endpoints.end()) {
            continue;
        }

        json components = json::array();
        for (const auto &component : e->get_known_mav_components()) {
            components.push_back({{"sysid", component.first}, {"compid", component.second}});
        }

        endpoints.push_back({{"name", e->get_name()},
                             {"type", e->get_type()},
                             {"group", e->get_group_name()},
                             {"fd", e->fd},
                             {"known_components", std::move(components)},
                             {"filters", filters_to_json(e->get_msg_id_filters())}});
    }

    return endpoints;
}

/**
 * Get the system ID of the own vehicle, as determined by mavlink-router from the first autopilot
 * (MAV_COMP_ID_AUTOPILOT1) seen on the configured "AutopilotEndpoint" (or on any endpoint).
 *
 * @return the system ID, or null if it is not determined yet.
 */
json get_own_sysid(const json & /* params */)
{
    const auto sysid = Mainloop::get_instance().get_own_sysid();
    return sysid >= 0 ? json(sysid) : json(nullptr);
}

json get_version(const json & /* params */)
{
    return json(GIT_VERSION);
}

/**
 * Find the endpoint with the given name.
 *
 * @throws ApiError with InvalidParams if no endpoint has that name, or more than one has it
 */
std::shared_ptr<Endpoint> find_endpoint(const std::string &name)
{
    const auto &endpoints = Mainloop::get_instance().get_endpoints();
    const auto has_name
        = [&name](const std::shared_ptr<Endpoint> &e) { return e->get_name() == name; };

    const auto matches = std::count_if(endpoints.begin(), endpoints.end(), has_name);
    if (matches == 0) {
        throw ApiError{ApiServerErrorCode::InvalidParams, "No endpoint named '" + name + "'"};
    }
    if (matches > 1) {
        throw ApiError{ApiServerErrorCode::InvalidParams,
                       "More than one endpoint is named '" + name + "'"};
    }

    return *std::find_if(endpoints.begin(), endpoints.end(), has_name);
}

const uint64_t max_msg_id = 0xFFFFFF; // MAVLink 2 message IDs are 24 bits

/**
 * Check that ids is an array of valid MAVLink message IDs, from 0 to max_msg_id.
 *
 * @return true if it is, false if not
 */
bool check_msg_ids(const json &ids)
{
    if (!ids.is_array()) {
        return false;
    }
    for (const json &id : ids) {
        // Negative and fractional numbers aren't unsigned
        if (!id.is_number_unsigned() || id.get<uint64_t>() > max_msg_id) {
            return false;
        }
    }
    return true;
}

/**
 * Replace some message ID filters of an endpoint, e.g. with these params:
 *
 *     {"endpoint_name": "GCS", "filters": {"block_msg_id_out": [24, 33], "allow_msg_id_in": []}}
 *
 * Every list in "filters" replaces the endpoint's matching list. Here, the endpoint's
 * block_msg_id_out becomes [24, 33], and its allow_msg_id_in filter is turned off
 * because the list is empty. Lists omitted from "filters" are not modified. If any list is
 * invalid, nothing changes. The new filters apply to messages routed from now on.
 *
 * To keep entries from the configuration and from other changes, an app reads the current
 * filters first (get_endpoints), adds or removes its own IDs, then sends the whole list back.
 * Only one app should change a given endpoint: two apps can undo each other's changes.
 *
 * Only the message ID filters can be changed here. The source system and component filters
 * (AllowSrcSysOut, ...) can only be set in the configuration.
 *
 * @return all filter lists of the endpoint, after the change
 */
json set_endpoint_filters(const json &params)
{
    if (!params.contains("endpoint_name") || !params["endpoint_name"].is_string()) {
        throw ApiError{ApiServerErrorCode::InvalidParams,
                       "Missing or invalid 'endpoint_name' parameter: must be a string"};
    }
    if (!params.contains("filters") || !params["filters"].is_object()) {
        throw ApiError{ApiServerErrorCode::InvalidParams,
                       "Missing or invalid 'filters' parameter: must be an object"};
    }
    const std::string name = params["endpoint_name"].get<std::string>();
    const json &requested_filters = params["filters"];

    const std::shared_ptr<Endpoint> endpoint = find_endpoint(name);
    if (endpoint->get_type() == ENDPOINT_TYPE_LOG) {
        throw ApiError{ApiServerErrorCode::InvalidParams,
                       "Endpoint '" + name + "' is a log, its messages can't be filtered"};
    }

    // Start from the current filters, so that the lists not given are kept
    json filters = filters_to_json(endpoint->get_msg_id_filters());

    for (const auto &item : requested_filters.items()) {
        const std::string &list_name = item.key();
        const json &ids = item.value();

        // filters holds every list, so a name that isn't in it is unknown
        if (!filters.contains(list_name)) {
            throw ApiError{ApiServerErrorCode::InvalidParams, "Unknown filter '" + list_name + "'"};
        }
        if (!check_msg_ids(ids)) {
            throw ApiError{ApiServerErrorCode::InvalidParams,
                           "Invalid '" + list_name
                               + "' filter: must be an array of message IDs from 0 to "
                               + std::to_string(max_msg_id)};
        }

        filters[list_name] = ids;
    }

    // Only now that every list is checked, apply them all at once
    log_info("API server: Setting filters of endpoint %s: %s",
             name.c_str(),
             requested_filters.dump().c_str());
    endpoint->set_msg_id_filters(filters_from_json(filters));

    return filters_to_json(endpoint->get_msg_id_filters());
}

} // namespace

// clang-format off
namespace api {

const ApiMethod methods[] = {
    {"get_endpoints",        get_endpoints},
    {"get_own_sysid",        get_own_sysid},
    {"get_version",          get_version},
    {"set_endpoint_filters", set_endpoint_filters},
    {}
};

} // namespace api
// clang-format on
