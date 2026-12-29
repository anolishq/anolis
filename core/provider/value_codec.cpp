#include "provider/value_codec.hpp"

#include <type_traits>

namespace anolis {
namespace provider {

namespace adpp = anolis::deviceprovider::v1;

values::Value to_value(const adpp::Value &value) {
    switch (value.kind_case()) {
        case adpp::Value::kDoubleValue:
            return value.double_value();
        case adpp::Value::kInt64Value:
            return value.int64_value();
        case adpp::Value::kUint64Value:
            return value.uint64_value();
        case adpp::Value::kBoolValue:
            return value.bool_value();
        case adpp::Value::kStringValue:
            return value.string_value();
        case adpp::Value::kBytesValue:
            return values::BytesValue{value.bytes_value()};
        case adpp::Value::KIND_NOT_SET:
            break;
    }
    return std::monostate{};
}

adpp::Value to_proto_value(const values::Value &value) {
    adpp::Value result;
    std::visit(
        [&result](const auto &held) {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, double>) {
                result.set_type(adpp::VALUE_TYPE_DOUBLE);
                result.set_double_value(held);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                result.set_type(adpp::VALUE_TYPE_INT64);
                result.set_int64_value(held);
            } else if constexpr (std::is_same_v<T, uint64_t>) {
                result.set_type(adpp::VALUE_TYPE_UINT64);
                result.set_uint64_value(held);
            } else if constexpr (std::is_same_v<T, bool>) {
                result.set_type(adpp::VALUE_TYPE_BOOL);
                result.set_bool_value(held);
            } else if constexpr (std::is_same_v<T, std::string>) {
                result.set_type(adpp::VALUE_TYPE_STRING);
                result.set_string_value(held);
            } else if constexpr (std::is_same_v<T, values::BytesValue>) {
                result.set_type(adpp::VALUE_TYPE_BYTES);
                result.set_bytes_value(held.bytes);
            } else {
                static_assert(std::is_same_v<T, std::monostate>, "every Value alternative is converted");
            }
        },
        value);
    return result;
}

// values::Quality numbers its members as the protocol does, so a quality
// converts by its number, and one the protocol does not name keeps it.
static_assert(static_cast<int>(values::Quality::Unspecified) == adpp::SignalValue_Quality_QUALITY_UNSPECIFIED &&
              static_cast<int>(values::Quality::Ok) == adpp::SignalValue_Quality_QUALITY_OK &&
              static_cast<int>(values::Quality::Stale) == adpp::SignalValue_Quality_QUALITY_STALE &&
              static_cast<int>(values::Quality::Fault) == adpp::SignalValue_Quality_QUALITY_FAULT &&
              static_cast<int>(values::Quality::Unknown) == adpp::SignalValue_Quality_QUALITY_UNKNOWN);

values::Quality to_quality(adpp::SignalValue_Quality quality) {
    return static_cast<values::Quality>(static_cast<int>(quality));
}

adpp::SignalValue_Quality to_proto_quality(values::Quality quality) {
    return static_cast<adpp::SignalValue_Quality>(static_cast<int>(quality));
}

static_assert(static_cast<int>(values::Status::Unspecified) == adpp::Status_Code_CODE_UNSPECIFIED &&
              static_cast<int>(values::Status::Ok) == adpp::Status_Code_CODE_OK &&
              static_cast<int>(values::Status::InvalidArgument) == adpp::Status_Code_CODE_INVALID_ARGUMENT &&
              static_cast<int>(values::Status::NotFound) == adpp::Status_Code_CODE_NOT_FOUND &&
              static_cast<int>(values::Status::FailedPrecondition) == adpp::Status_Code_CODE_FAILED_PRECONDITION &&
              static_cast<int>(values::Status::OutOfRange) == adpp::Status_Code_CODE_OUT_OF_RANGE &&
              static_cast<int>(values::Status::Unimplemented) == adpp::Status_Code_CODE_UNIMPLEMENTED &&
              static_cast<int>(values::Status::DeadlineExceeded) == adpp::Status_Code_CODE_DEADLINE_EXCEEDED &&
              static_cast<int>(values::Status::Unavailable) == adpp::Status_Code_CODE_UNAVAILABLE &&
              static_cast<int>(values::Status::ResourceExhausted) == adpp::Status_Code_CODE_RESOURCE_EXHAUSTED &&
              static_cast<int>(values::Status::Internal) == adpp::Status_Code_CODE_INTERNAL &&
              static_cast<int>(values::Status::DataLoss) == adpp::Status_Code_CODE_DATA_LOSS);

values::Status to_status(adpp::Status_Code code) { return static_cast<values::Status>(static_cast<int>(code)); }

adpp::Status_Code to_proto_status(values::Status status) {
    return static_cast<adpp::Status_Code>(static_cast<int>(status));
}

std::vector<Sample> to_samples(const adpp::ReadSignalsResponse &response) {
    std::vector<Sample> samples;
    samples.reserve(static_cast<size_t>(response.values_size()));
    for (const auto &signal_value : response.values()) {
        Sample sample;
        sample.signal_id = signal_value.signal_id();
        sample.value = to_value(signal_value.value());
        sample.quality = to_quality(signal_value.quality());
        if (signal_value.has_timestamp()) {
            const auto &proto_ts = signal_value.timestamp();
            auto duration = std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(proto_ts.seconds()) + std::chrono::nanoseconds(proto_ts.nanos()));
            sample.timestamp = std::chrono::system_clock::time_point(duration);
        }
        samples.push_back(std::move(sample));
    }
    return samples;
}

Done to_done(const adpp::CallResponse &response) {
    Done done;
    for (const auto &[name, value] : response.results()) {
        done.results.emplace(name, to_value(value));
    }
    return done;
}

values::ValueType to_value_type(adpp::ValueType type) {
    switch (type) {
        case adpp::VALUE_TYPE_BOOL:
            return values::ValueType::Bool;
        case adpp::VALUE_TYPE_INT64:
            return values::ValueType::Int64;
        case adpp::VALUE_TYPE_UINT64:
            return values::ValueType::Uint64;
        case adpp::VALUE_TYPE_DOUBLE:
            return values::ValueType::Double;
        case adpp::VALUE_TYPE_STRING:
            return values::ValueType::String;
        case adpp::VALUE_TYPE_BYTES:
            return values::ValueType::Bytes;
        default:
            return values::ValueType::Unspecified;
    }
}

adpp::ValueType to_proto_value_type(values::ValueType type) {
    switch (type) {
        case values::ValueType::Bool:
            return adpp::VALUE_TYPE_BOOL;
        case values::ValueType::Int64:
            return adpp::VALUE_TYPE_INT64;
        case values::ValueType::Uint64:
            return adpp::VALUE_TYPE_UINT64;
        case values::ValueType::Double:
            return adpp::VALUE_TYPE_DOUBLE;
        case values::ValueType::String:
            return adpp::VALUE_TYPE_STRING;
        case values::ValueType::Bytes:
            return adpp::VALUE_TYPE_BYTES;
        case values::ValueType::Unspecified:
            break;
    }
    return adpp::VALUE_TYPE_UNSPECIFIED;
}

}  // namespace provider
}  // namespace anolis
