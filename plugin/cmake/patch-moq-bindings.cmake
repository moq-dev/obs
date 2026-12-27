# Remove when https://github.com/moq-dev/moq/issues/14504 reaches the pinned
# generator and release archives. Match the whole converter so drift fails the build.
if(NOT DEFINED BINDINGS OR BINDINGS STREQUAL "")
  message(FATAL_ERROR "BINDINGS must name generated moq.cpp")
endif()
if(NOT EXISTS "${BINDINGS}")
  message(FATAL_ERROR "generated bindings not found: ${BINDINGS}")
endif()
file(READ "${BINDINGS}" source)
if(source MATCHES "obs-moq: bulk-copy byte converter")
  if(NOT DEFINED OUTPUT)
    set(OUTPUT "${BINDINGS}")
  endif()
  file(WRITE "${OUTPUT}" "${source}")
  return()
endif()
string(REPLACE "#include <string>\n" "#include <limits>\n#include <string>\n" source "${source}")
set(
  old
  [=[std::vector<uint8_t> FfiConverterBytes::read(RustStream &stream) {
    std::vector<uint8_t> ret;
    int32_t count;
    stream >> count;

    ret.reserve(count);

    for (decltype(count) i = 0; i < count; i++) {
        uint8_t elem;
        stream >> elem;
        ret.push_back(elem);
    }

    return ret;
}

void FfiConverterBytes::write(RustStream &stream, const std::vector<uint8_t> &val) {
    stream << static_cast<int32_t>(val.size());

    for (auto &elem : val) {
        stream << elem;
    }
}

uint64_t FfiConverterBytes::allocation_size(const std::vector<uint8_t> &val) {
    return static_cast<uint64_t>(sizeof(int32_t) + sizeof(uint8_t) * val.size());
}]=]
)
set(
  new
  [=[// obs-moq: bulk-copy byte converter
std::vector<uint8_t> FfiConverterBytes::read(RustStream &stream) {
    int32_t count = 0;
    stream >> count;
    if (!stream || count < 0 ||
        static_cast<std::streamsize>(count) > stream.rdbuf()->in_avail()) {
        throw std::runtime_error("invalid byte buffer length");
    }

    std::vector<uint8_t> ret(static_cast<size_t>(count));
    if (count && !stream.read(reinterpret_cast<char *>(ret.data()), count)) {
        throw std::runtime_error("truncated byte buffer");
    }
    return ret;
}

void FfiConverterBytes::write(RustStream &stream, const std::vector<uint8_t> &val) {
    if (val.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        throw std::length_error("byte buffer is too large");
    }
    stream << static_cast<int32_t>(val.size());
    if (!val.empty()) {
        stream.write(reinterpret_cast<const char *>(val.data()), static_cast<std::streamsize>(val.size()));
    }
}

uint64_t FfiConverterBytes::allocation_size(const std::vector<uint8_t> &val) {
    if (val.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        throw std::length_error("byte buffer is too large");
    }
    return static_cast<uint64_t>(sizeof(int32_t) + val.size());
}]=]
)

string(REPLACE "${old}" "${new}" patched "${source}")
string(FIND "${patched}" "${new}" found)
if(found EQUAL -1)
  message(
    FATAL_ERROR
    "Unexpected FfiConverterBytes in ${BINDINGS}. Check whether upstream still needs the bulk-copy patch."
  )
endif()
if(NOT DEFINED OUTPUT)
  set(OUTPUT "${BINDINGS}")
endif()
file(WRITE "${OUTPUT}" "${patched}")
