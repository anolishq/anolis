#pragma once

/**
 * @file health_codec.hpp
 * @brief A provider's GetHealth reply, converted to the runtime's own types (#1101).
 */

#include "anolis/deviceprovider/v1/health.pb.h"
#include "provider/provider_report.hpp"

namespace anolis {
namespace provider {

/**
 * @brief The report in a GetHealth reply.
 *
 * States convert by number, so one the protocol does not name keeps it. The
 * devices keep the provider's order, duplicates included.
 */
ProviderReport to_provider_report(const anolis::deviceprovider::v1::GetHealthResponse &response);

}  // namespace provider
}  // namespace anolis
