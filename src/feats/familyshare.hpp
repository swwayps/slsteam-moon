#pragma once

#include "../sdk/CNetPacket.hpp"

#include <cstdint>
#include <string_view>

namespace FamilyShare
{
inline constexpr std::uint32_t kServiceMethod = 146;
inline constexpr std::uint32_t kSharedLibraryStopPlaying = 9406;
// Account-level sign-out. When the single-copy lock resolves (or the borrowed
// session collides with the lender's), the CM servers push:
//   757 k_EMsgClientLoggedOff  reason "Logged In Elsewhere" -> client
//       AsyncDisconnects -> "This account logged in on another computer".
//   706 k_EMsgClientLogOff     server-initiated forced logoff.
// Choking both keeps the account connected through the family lock instead of
// bouncing it off the CM session.
inline constexpr std::uint32_t kClientLoggedOff = 757;
inline constexpr std::uint32_t kClientLogOff = 706;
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

	// 9406: the server's "stop playing this borrowed title" push (game
	// soft-kill). 757/706: the account sign-out. All dropped before dispatch.
	if (protobufType == kSharedLibraryStopPlaying
	    || protobufType == kClientLoggedOff
	    || protobufType == kClientLogOff)
		return true;

	return protobufType == kServiceMethod
	    && hasTargetJobName
	    && shouldBlockJobName(targetJobName);
}

// The CM receive hook's decision for one protobuf packet. Every CM packet
// passes here; service-method frames get their header parsed for the job
// name, the rest are decided from their type alone.
inline bool shouldChoke(bool enabled, const CNetPacket& packet)
{
	const std::uint32_t type = packet.getProtoBufType();
	if (!enabled)
		return false;

	if (type == kSharedLibraryStopPlaying
	    || type == kClientLoggedOff
	    || type == kClientLogOff)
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
