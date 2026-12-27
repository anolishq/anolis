// Stands in for the generated protobuf header, to show how the controller uses it:
// as plain data. It has the part of the generated interface that the controller
// and its tests call, and no serialization. Only run.sh puts it on an include
// path. See ../README.md.
// clang-format off: a field to a macro reads better than what it makes of them.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <variant>
#include <vector>
namespace anolis::deviceprovider::v1 {
#define F(T, n) T n##_{}; const T& n() const { return n##_; } void set_##n(T v) { n##_ = std::move(v); }
#define M(T, n) T n##_{}; const T& n() const { return n##_; } T* mutable_##n() { return &n##_; }
#define O(T, n) std::optional<T> n##_; bool has_##n() const { return n##_.has_value(); } T n() const { return n##_.value_or(T{}); } void set_##n(T v) { n##_ = v; }
#define R(T, n) std::vector<T> n##_; const std::vector<T>& n() const { return n##_; } T* add_##n() { return &n##_.emplace_back(); } void add_##n(T v) { n##_.push_back(std::move(v)); } int n##_size() const { return (int)n##_.size(); }
#define K(T, n, tag) bool has_##n() const { return kind_.index() == tag; } T n() const { auto* p = std::get_if<tag>(&kind_); return p ? *p : T{}; } void set_##n(T v) { kind_.emplace<tag>(std::move(v)); }
using StrMap = std::map<std::string, std::string>;
enum ValueType { VALUE_TYPE_UNSPECIFIED, VALUE_TYPE_BOOL, VALUE_TYPE_INT64, VALUE_TYPE_UINT64, VALUE_TYPE_DOUBLE, VALUE_TYPE_STRING, VALUE_TYPE_BYTES };
inline bool ValueType_IsValid(int v) { return v >= 0 && v <= 6; }
struct Value {
    enum KindCase { KIND_NOT_SET = 0, kBoolValue = 2, kInt64Value, kUint64Value, kDoubleValue, kStringValue, kBytesValue };
    F(ValueType, type)
    std::variant<std::monostate, bool, int64_t, uint64_t, double, std::string, std::string> kind_;
    K(bool, bool_value, 1) K(int64_t, int64_value, 2) K(uint64_t, uint64_value, 3) K(double, double_value, 4)
    K(std::string, string_value, 5) K(std::string, bytes_value, 6)
    KindCase kind_case() const { return kind_.index() ? KindCase(kind_.index() + 1) : KIND_NOT_SET; }
};
enum Status_Code { Status_Code_CODE_UNSPECIFIED = 0, Status_Code_CODE_OK = 1, Status_Code_CODE_INVALID_ARGUMENT = 10, Status_Code_CODE_NOT_FOUND, Status_Code_CODE_FAILED_PRECONDITION, Status_Code_CODE_OUT_OF_RANGE, Status_Code_CODE_UNIMPLEMENTED, Status_Code_CODE_DEADLINE_EXCEEDED = 20, Status_Code_CODE_UNAVAILABLE, Status_Code_CODE_RESOURCE_EXHAUSTED, Status_Code_CODE_INTERNAL = 30, Status_Code_CODE_DATA_LOSS };
inline std::string Status_Code_Name(int c) { switch (c) { case 0: return "CODE_UNSPECIFIED"; case 1: return "CODE_OK"; case 10: return "CODE_INVALID_ARGUMENT"; case 11: return "CODE_NOT_FOUND"; case 12: return "CODE_FAILED_PRECONDITION"; case 13: return "CODE_OUT_OF_RANGE"; case 14: return "CODE_UNIMPLEMENTED"; case 20: return "CODE_DEADLINE_EXCEEDED"; case 21: return "CODE_UNAVAILABLE"; case 22: return "CODE_RESOURCE_EXHAUSTED"; case 30: return "CODE_INTERNAL"; case 31: return "CODE_DATA_LOSS"; default: return ""; } }
enum SignalValue_Quality { SignalValue_Quality_QUALITY_UNSPECIFIED, SignalValue_Quality_QUALITY_OK, SignalValue_Quality_QUALITY_STALE, SignalValue_Quality_QUALITY_FAULT, SignalValue_Quality_QUALITY_UNKNOWN };
inline std::string SignalValue_Quality_Name(int q) { static const char* n[] = {"QUALITY_UNSPECIFIED", "QUALITY_OK", "QUALITY_STALE", "QUALITY_FAULT", "QUALITY_UNKNOWN"}; return q >= 0 && q < 5 ? n[q] : ""; }
enum FunctionPolicy_Category { FunctionPolicy_Category_CATEGORY_UNSPECIFIED, FunctionPolicy_Category_CATEGORY_READ, FunctionPolicy_Category_CATEGORY_CONFIG, FunctionPolicy_Category_CATEGORY_ACTUATE };
struct FunctionPolicy { F(FunctionPolicy_Category, category) R(std::string, allowed_modes) F(bool, requires_lease) F(uint32_t, min_interval_ms) };
struct ArgSpec { F(std::string, name) F(ValueType, type) F(std::string, unit) F(std::string, description) F(bool, required) O(double, min_double) O(double, max_double) O(int64_t, min_int64) O(int64_t, max_int64) O(uint64_t, min_uint64) O(uint64_t, max_uint64) R(std::string, allowed_values) };
struct FunctionSpec { F(uint32_t, function_id) F(std::string, name) F(std::string, description) M(FunctionPolicy, policy) R(ArgSpec, args) };
struct SignalSpec { F(std::string, signal_id) F(std::string, name) F(std::string, description) F(ValueType, value_type) F(std::string, unit) F(double, poll_hint_hz) F(uint32_t, stale_after_ms) };
struct CapabilitySet { R(FunctionSpec, functions) R(SignalSpec, signals) };
struct Device { F(std::string, device_id) F(std::string, provider_name) F(std::string, type_id) F(std::string, type_version) F(std::string, label) F(std::string, address) M(StrMap, tags) };
struct DescribeDeviceResponse { M(Device, device) M(CapabilitySet, capabilities) };
struct Timestamp { F(int64_t, seconds) F(int32_t, nanos) };
struct SignalValue { F(std::string, signal_id) M(Value, value) F(SignalValue_Quality, quality) std::optional<Timestamp> ts_; bool has_timestamp() const { return ts_.has_value(); } Timestamp timestamp() const { return ts_.value_or(Timestamp{}); } Timestamp* mutable_timestamp() { if (!ts_) ts_.emplace(); return &*ts_; } };
struct ReadSignalsResponse { R(SignalValue, values) };
using ValueMap = std::map<std::string, Value>;
struct CallResponse { M(ValueMap, results) };
struct HelloResponse {};
struct ProviderHealth { enum State { STATE_UNSPECIFIED, STATE_OK, STATE_DEGRADED, STATE_FAULT }; F(State, state) F(std::string, message) M(StrMap, metrics) };
struct DeviceHealth { enum State { STATE_UNSPECIFIED, STATE_OK, STATE_STALE, STATE_UNREACHABLE, STATE_FAULT }; F(std::string, device_id) F(State, state) F(std::string, message) O(Timestamp, last_seen) M(StrMap, metrics) };
struct GetHealthResponse { M(ProviderHealth, provider) R(DeviceHealth, devices) };
#undef F
#undef M
#undef O
#undef R
#undef K
}  // namespace anolis::deviceprovider::v1
// clang-format on
