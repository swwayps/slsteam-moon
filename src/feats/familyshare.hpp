#pragma once

#include "../sdk/CNetPacket.hpp"

#include <cstdint>
#include <string_view>

namespace FamilyShare
{
inline constexpr std::uint32_t kServiceMethod = 146;
inline constexpr std::uint32_t kSharedLibraryStopPlaying = 9406;
inline constexpr std::string_view kNotifyRunningApps =
	"FamilyGroupsClient.NotifyRunningApps#1";
inline constexpr std::string_view kNotifyGroupChanged =
	"FamilyGroupsClient.NotifyGroupChanged#1";
inline constexpr std::string_view kNotifyGroupStatus =
	"FamilyGroupsClient.NotifyGroupStatus#1";

// Every FamilyGroups push that drives the shared-library state machine.
// NotifyRunningApps#1 tells the client who is playing which borrowed title
// (the "current player" reconciliation); NotifyGroupChanged#1 and
// NotifyGroupStatus#1 can drop or rewrite the shared license state mid
// session. All three feed the lock that ends in a SharedLibraryStopPlaying
// kill, so the bypass blocks all of them.
inline bool shouldBlockJobName(std::string_view targetJobName)
{
	return targetJobName == kNotifyRunningApps
	    || targetJobName == kNotifyGroupChanged
	    || targetJobName == kNotifyGroupStatus;
}

inline bool shouldBlock(
	bool enabled,
	std::uint32_t protobufType,
	bool hasTargetJobName,
	std::string_view targetJobName)
{
	if (!enabled)
		return false;

	// k_EMsgClientSharedLibraryStopPlaying (EMsg 9406) is the server's
	// "stop playing this borrowed title" push. The client handler counts
	// down seconds_left and then soft-kills the running game process
	// (LCT 3 -> 0, process exit -1). This is the actual kill; dropping the
	// packet before Steam's dispatch is what keeps both family members in
	// the same game.
	if (protobufType == kSharedLibraryStopPlaying)
		return true;

	return protobufType == kServiceMethod
	    && hasTargetJobName
	    && shouldBlockJobName(targetJobName);
}

// The CM receive hook's decision for one protobuf packet. Every CM packet
// passes here; service-method frames get their header parsed for the job
// name, the 9406 stop-playing frame is decided from its type alone.
inline bool shouldChoke(bool enabled, const CNetPacket& packet)
{
	const std::uint32_t type = packet.getProtoBufType();
	if (!enabled)
		return false;

	if (type == kSharedLibraryStopPlaying)
		return true;

	if (type != kServiceMethod)
		return false;

	CMsgProtoBufHeader header;
	if (!packet.deserializeHeader(header)) return false;
	const bool hasTargetJobName = header.has_target_job_name();
	return shouldBlock(
		enabled, type, hasTargetJobName,
		hasTargetJobName ? std::string_view(header.target_job_name())
		                 : std::string_view{});
}
} // namespace FamilyShare
