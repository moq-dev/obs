// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Include once per test binary. The stubs also satisfy libobs calls from
// separately compiled plugin sources, so their definitions need external linkage.
#include <obs.h>

#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

struct obs_data {
	using Values = std::map<std::string, std::variant<std::string, long long, bool>>;
	Values values, defaults;

	// The output test observes the order of writes within one encoder update.
	std::vector<std::pair<std::string, long long>> int_writes;
	const char *(*read_string)(const char *) = nullptr;

	template<typename T> const T &get(const char *key) const
	{
		if (auto it = values.find(key); it != values.end())
			return std::get<T>(it->second);
		if (auto it = defaults.find(key); it != defaults.end())
			return std::get<T>(it->second);
		static const T empty{};
		return empty;
	}
};

namespace ObsStub {
std::atomic<long> live_allocs{0};
void (*on_log)(const char *, va_list) = nullptr;
void (*on_text)(const char *, const char *, obs_text_type) = nullptr;
bool source_showing = true;
} // namespace ObsStub

extern "C" {

bool obs_source_showing(const obs_source_t *)
{
	return ObsStub::source_showing;
}

obs_data_t *obs_data_create()
{
	return new obs_data;
}

void obs_data_release(obs_data_t *data)
{
	delete data;
}

bool obs_data_has_user_value(obs_data_t *data, const char *key)
{
	return data->values.count(key);
}

void obs_data_erase(obs_data_t *data, const char *key)
{
	data->values.erase(key);
	data->defaults.erase(key);
}

const char *obs_data_get_string(obs_data_t *data, const char *key)
{
	if (data->read_string)
		return data->read_string(key);
	return data->get<std::string>(key).c_str();
}

long long obs_data_get_int(obs_data_t *data, const char *key)
{
	return data->get<long long>(key);
}

bool obs_data_get_bool(obs_data_t *data, const char *key)
{
	return data->get<bool>(key);
}

void obs_data_set_string(obs_data_t *data, const char *key, const char *value)
{
	data->values[key] = std::string(value);
}

void obs_data_set_int(obs_data_t *data, const char *key, long long value)
{
	data->values[key] = value;
	data->int_writes.emplace_back(key, value);
}

void obs_data_set_bool(obs_data_t *data, const char *key, bool value)
{
	data->values[key] = value;
}

void obs_data_set_default_string(obs_data_t *data, const char *key, const char *value)
{
	data->defaults[key] = std::string(value);
}

void obs_data_set_default_int(obs_data_t *data, const char *key, long long value)
{
	data->defaults[key] = value;
}

void obs_data_set_default_bool(obs_data_t *data, const char *key, bool value)
{
	data->defaults[key] = value;
}

// Stdio locking here would hide races between OBS and worker threads.
void blog(int, const char *format, ...)
{
	if (!ObsStub::on_log)
		return;
	va_list args;
	va_start(args, format);
	ObsStub::on_log(format, args);
	va_end(args);
}

void *brealloc(void *ptr, size_t size)
{
	const bool fresh = !ptr;
	void *result = std::realloc(ptr, size ? size : 1);
	if (!result)
		std::abort();
	if (fresh)
		ObsStub::live_allocs++;
	return result;
}

void *bmalloc(size_t size)
{
	return brealloc(nullptr, size);
}

void bfree(void *ptr)
{
	if (ptr)
		ObsStub::live_allocs--;
	std::free(ptr);
}

void *bmemdup(const void *ptr, size_t size)
{
	void *copy = bmalloc(size);
	if (ptr)
		std::memcpy(copy, ptr, size);
	return copy;
}

obs_properties_t *obs_properties_create()
{
	return nullptr;
}

obs_property_t *obs_properties_add_bool(obs_properties_t *, const char *, const char *)
{
	return nullptr;
}

obs_property_t *obs_properties_add_text(obs_properties_t *, const char *name, const char *label, obs_text_type type)
{
	if (ObsStub::on_text)
		ObsStub::on_text(name, label, type);
	return nullptr;
}

obs_property_t *obs_properties_add_int(obs_properties_t *, const char *, const char *, int, int, int)
{
	return nullptr;
}

obs_property_t *obs_properties_add_path(obs_properties_t *, const char *, const char *, obs_path_type, const char *,
					const char *)
{
	return nullptr;
}

obs_property_t *obs_properties_add_list(obs_properties_t *, const char *, const char *, obs_combo_type,
					obs_combo_format)
{
	return nullptr;
}

obs_property_t *obs_properties_add_group(obs_properties_t *, const char *, const char *, obs_group_type,
					 obs_properties_t *)
{
	return nullptr;
}

size_t obs_property_list_add_string(obs_property_t *, const char *, const char *)
{
	return 0;
}

void obs_property_set_long_description(obs_property_t *, const char *) {}
void obs_property_set_enabled(obs_property_t *, bool) {}

} // extern "C"
