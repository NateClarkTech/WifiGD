#include "network_backend_macos.h"

#include "../../console_log.h"

#import <CoreLocation/CoreLocation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <godot_cpp/variant/utility_functions.hpp>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/types.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

// Must be at global scope (Objective-C types cannot live inside C++ namespaces).
@interface WifiGDLocationDelegate : NSObject <CLLocationManagerDelegate>
@property(nonatomic, assign) BOOL finished;
@property(nonatomic, assign) CLAuthorizationStatus final_status;
@end

@implementation WifiGDLocationDelegate
- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager {
	self.final_status = manager.authorizationStatus;
	if (self.final_status != kCLAuthorizationStatusNotDetermined) {
		self.finished = YES;
	}
}

- (void)locationManager:(CLLocationManager *)manager didChangeAuthorizationStatus:(CLAuthorizationStatus)status {
	self.final_status = status;
	if (status != kCLAuthorizationStatusNotDetermined) {
		self.finished = YES;
	}
}
@end

namespace wifigd {

namespace {

struct InterfaceSnapshot {
	godot::String name;
	godot::String mac_address;
	godot::String ip_address;
	godot::String gateway;
	godot::String dns_primary;
	bool is_up = false;
	bool is_running = false;
	bool is_loopback = false;
	AdapterType type = AdapterType::OTHER;
};

godot::String nsstring_to_godot(NSString *value) {
	if (value == nil || value.length == 0) {
		return godot::String();
	}
	return godot::String::utf8([value UTF8String]);
}

NSString *godot_to_nsstring(const godot::String &value) {
	const godot::CharString utf8 = value.utf8();
	return [NSString stringWithUTF8String:utf8.get_data()];
}

godot::String mac_from_sockaddr(const sockaddr_dl *sdl) {
	if (sdl == nullptr || sdl->sdl_alen < 6) {
		return godot::String();
	}
	const unsigned char *mac = reinterpret_cast<const unsigned char *>(LLADDR(sdl));
	char buffer[18];
	std::snprintf(buffer, sizeof(buffer), "%02x:%02x:%02x:%02x:%02x:%02x",
			mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return godot::String(buffer);
}

godot::String ip_from_sockaddr(const sockaddr *addr) {
	if (addr == nullptr) {
		return godot::String();
	}

	char buffer[INET6_ADDRSTRLEN] = {};
	if (addr->sa_family == AF_INET) {
		const auto *in = reinterpret_cast<const sockaddr_in *>(addr);
		if (inet_ntop(AF_INET, &in->sin_addr, buffer, sizeof(buffer)) == nullptr) {
			return godot::String();
		}
		return godot::String(buffer);
	}
	if (addr->sa_family == AF_INET6) {
		const auto *in6 = reinterpret_cast<const sockaddr_in6 *>(addr);
		if (IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr)) {
			return godot::String();
		}
		if (inet_ntop(AF_INET6, &in6->sin6_addr, buffer, sizeof(buffer)) == nullptr) {
			return godot::String();
		}
		return godot::String(buffer);
	}
	return godot::String();
}

godot::String security_type_from_network(CWNetwork *network) {
	if (network == nil) {
		return "unknown";
	}

	// Prefer modern WPA3/WPA2 labels when the network advertises them.
	if ([network supportsSecurity:kCWSecurityWPA3Personal] ||
			[network supportsSecurity:kCWSecurityWPA3Transition] ||
			[network supportsSecurity:kCWSecurityWPA3Enterprise]) {
		return "wpa3";
	}
	if ([network supportsSecurity:kCWSecurityWPA2Personal] ||
			[network supportsSecurity:kCWSecurityWPA2Enterprise] ||
			[network supportsSecurity:kCWSecurityPersonal] ||
			[network supportsSecurity:kCWSecurityEnterprise]) {
		return "wpa2";
	}
	if ([network supportsSecurity:kCWSecurityWPAPersonal] ||
			[network supportsSecurity:kCWSecurityWPAEnterprise] ||
			[network supportsSecurity:kCWSecurityWPAPersonalMixed] ||
			[network supportsSecurity:kCWSecurityWPAEnterpriseMixed]) {
		return "wpa";
	}
	if ([network supportsSecurity:kCWSecurityDynamicWEP] ||
			[network supportsSecurity:kCWSecurityWEP]) {
		return "wep";
	}
	if ([network supportsSecurity:kCWSecurityOWE] ||
			[network supportsSecurity:kCWSecurityOWETransition] ||
			[network supportsSecurity:kCWSecurityNone]) {
		return "open";
	}
	return "secured";
}

bool network_is_secured(CWNetwork *network) {
	const godot::String security = security_type_from_network(network);
	return security != "open" && security != "unknown";
}

int rssi_to_signal_strength(NSInteger rssi_value) {
	// Typical 802.11 RSSI range roughly -100..-30 dBm.
	const int rssi = static_cast<int>(rssi_value);
	const int clamped = std::max(-100, std::min(-30, rssi));
	return static_cast<int>(((clamped + 100) * 100) / 70);
}

void frequency_to_band_and_channel(int frequency_mhz, int &channel, godot::String &band) {
	channel = 0;
	band = "";
	if (frequency_mhz <= 0) {
		return;
	}

	if (frequency_mhz >= 5925) {
		band = "6";
	} else if (frequency_mhz >= 4900) {
		band = "5";
	} else {
		band = "2.4";
	}

	if (frequency_mhz >= 2412 && frequency_mhz <= 2484) {
		if (frequency_mhz == 2484) {
			channel = 14;
		} else {
			channel = ((frequency_mhz - 2412) / 5) + 1;
		}
	} else if (frequency_mhz >= 5170 && frequency_mhz <= 5825) {
		channel = (frequency_mhz - 5000) / 5;
	} else if (frequency_mhz >= 5955 && frequency_mhz <= 7115) {
		channel = (frequency_mhz - 5950) / 5;
	}
}

int channel_number_from_cw(CWChannel *channel) {
	return channel != nil ? static_cast<int>(channel.channelNumber) : 0;
}

int frequency_from_cw_channel(CWChannel *channel) {
	if (channel == nil) {
		return 0;
	}

	const int channel_number = static_cast<int>(channel.channelNumber);
	switch (channel.channelBand) {
		case kCWChannelBand2GHz:
			if (channel_number == 14) {
				return 2484;
			}
			if (channel_number >= 1 && channel_number <= 13) {
				return 2412 + ((channel_number - 1) * 5);
			}
			break;
		case kCWChannelBand5GHz:
			if (channel_number > 0) {
				return 5000 + (channel_number * 5);
			}
			break;
		case kCWChannelBand6GHz:
			if (channel_number > 0) {
				return 5950 + (channel_number * 5);
			}
			break;
		default:
			break;
	}
	return 0;
}

godot::String band_from_cw_channel(CWChannel *channel) {
	if (channel == nil) {
		return "";
	}
	switch (channel.channelBand) {
		case kCWChannelBand2GHz:
			return "2.4";
		case kCWChannelBand5GHz:
			return "5";
		case kCWChannelBand6GHz:
			return "6";
		default:
			return "";
	}
}

godot::String describe_nserror(NSError *error, const godot::String &fallback) {
	if (error == nil) {
		return fallback;
	}

	const godot::String message = nsstring_to_godot(error.localizedDescription);
	const NSInteger code = error.code;

	switch (code) {
		case kCWEAPOLErr:
		case kCWInvalidPMKErr:
		case kCWChallengeFailureErr:
		case kCWAuthenticationAlgorithmUnsupportedErr:
		case kCWAssociationDeniedErr:
		case kCWReassociationDeniedErr:
			return "Authentication failed. Check the password.";
		case kCWTimeoutErr:
		case kCWSupplicantTimeoutErr:
			return "Wi-Fi operation timed out.";
		case kCWOperationNotPermittedErr:
			return "Permission denied. Enable Location Services for this app and allow Wi-Fi control.";
		case kCWNotSupportedErr:
			return message.is_empty() ? "Wi-Fi operation is not supported on this interface." : message;
		case kCWInvalidParameterErr:
		case kCWInvalidFormatErr:
			return message.is_empty() ? "Invalid Wi-Fi request." : message;
		case kCWReferenceNotBoundErr:
			return "Network not found. Scan again and retry.";
		default:
			break;
	}

	return message.is_empty() ? fallback : message;
}

void log_nserror(const godot::String &operation, NSError *error) {
	if (error == nil) {
		return;
	}
	log_to_console("[WifiGD] " + operation + ": " + nsstring_to_godot(error.localizedDescription) +
			" (domain=" + nsstring_to_godot(error.domain) +
			" code=" + godot::String::num_int64(static_cast<int64_t>(error.code)) + ")");
}

CWInterface *default_wifi_interface() {
	CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
	if (client == nil) {
		return nil;
	}
	return [client interface];
}

// CoreWLAN SSID/scan is gated by Location Services. A bare scan never registers the host
// app in System Settings; requesting authorization via Core Location does.
bool ensure_location_authorization_for_wifi(godot::String &error_out) {
	if (![CLLocationManager locationServicesEnabled]) {
		error_out =
				"Location Services are turned off. Enable them in System Settings → Privacy & Security → Location Services, then scan again.";
		return false;
	}

	CLLocationManager *manager = [[CLLocationManager alloc] init];
	WifiGDLocationDelegate *delegate = [[WifiGDLocationDelegate alloc] init];
	delegate.finished = NO;
	delegate.final_status = manager.authorizationStatus;
	manager.delegate = delegate;

	CLAuthorizationStatus status = manager.authorizationStatus;
	if (status == kCLAuthorizationStatusNotDetermined) {
		log_to_console("[WifiGD] Requesting Location authorization for Wi-Fi scan/SSID.");
		// Prefer when-in-use; on older macOS this still registers the host app for Location.
		[manager requestWhenInUseAuthorization];

		// Wait briefly for the user to answer the system prompt (scan runs on a worker thread).
		const NSTimeInterval timeout_sec = 20.0;
		const NSTimeInterval step = 0.05;
		NSTimeInterval waited = 0.0;
		while (!delegate.finished && waited < timeout_sec) {
			[[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:step]];
			[NSThread sleepForTimeInterval:step];
			waited += step * 2.0;
			// Some systems update status without the delegate firing on background threads.
			if (manager.authorizationStatus != kCLAuthorizationStatusNotDetermined) {
				delegate.final_status = manager.authorizationStatus;
				delegate.finished = YES;
				break;
			}
		}
		status = delegate.finished ? delegate.final_status : manager.authorizationStatus;
	}

	if (status == kCLAuthorizationStatusAuthorized || status == kCLAuthorizationStatusAuthorizedAlways) {
		return true;
	}
	if (status == kCLAuthorizationStatusNotDetermined) {
		error_out =
				"Location permission is still pending. Allow Location for this app when prompted, or enable it in System Settings → Privacy & Security → Location Services.";
		return false;
	}

	error_out =
			"Location permission is required to scan Wi-Fi networks. Enable Location Services for this app in System Settings → Privacy & Security → Location Services.";
	return false;
}

CWInterface *resolve_wifi_interface(const godot::String &adapter_id, godot::String &error_out) {
	CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
	if (client == nil) {
		error_out = "CoreWLAN is not available.";
		return nil;
	}

	if (adapter_id.is_empty()) {
		CWInterface *iface = [client interface];
		if (iface == nil) {
			error_out = "No Wi-Fi interface available.";
		}
		return iface;
	}

	NSString *name = godot_to_nsstring(adapter_id);
	CWInterface *iface = [client interfaceWithName:name];
	if (iface == nil) {
		// Fall back to matching BSD name from the interface list.
		NSArray<CWInterface *> *interfaces = [client interfaces];
		for (CWInterface *candidate in interfaces) {
			if ([candidate.interfaceName isEqualToString:name]) {
				return candidate;
			}
		}
		error_out = "Wi-Fi adapter not found: " + adapter_id;
		return nil;
	}
	return iface;
}

std::map<godot::String, godot::String> query_default_gateways() {
	std::map<godot::String, godot::String> gateways;

	int mib[6] = { CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_GATEWAY };
	size_t needed = 0;
	if (sysctl(mib, 6, nullptr, &needed, nullptr, 0) < 0 || needed == 0) {
		return gateways;
	}

	std::vector<char> buffer(needed);
	if (sysctl(mib, 6, buffer.data(), &needed, nullptr, 0) < 0) {
		return gateways;
	}

	char *end = buffer.data() + needed;
	for (char *next = buffer.data(); next < end;) {
		auto *rtm = reinterpret_cast<rt_msghdr *>(next);
		if (rtm->rtm_addrs & RTA_GATEWAY) {
			char *addr_ptr = reinterpret_cast<char *>(rtm + 1);
			sockaddr *addrs[RTAX_MAX] = {};
			for (int i = 0; i < RTAX_MAX; i++) {
				if (rtm->rtm_addrs & (1 << i)) {
					addrs[i] = reinterpret_cast<sockaddr *>(addr_ptr);
					addr_ptr += (addrs[i]->sa_len > 0) ? ((addrs[i]->sa_len + 3) & ~3) : sizeof(u_long);
				}
			}

			if (addrs[RTAX_GATEWAY] != nullptr && addrs[RTAX_GATEWAY]->sa_family == AF_INET) {
				const godot::String gateway = ip_from_sockaddr(addrs[RTAX_GATEWAY]);
				// Default route: destination is 0.0.0.0.
				if (addrs[RTAX_DST] != nullptr && addrs[RTAX_DST]->sa_family == AF_INET) {
					const auto *dst = reinterpret_cast<const sockaddr_in *>(addrs[RTAX_DST]);
					if (dst->sin_addr.s_addr == 0 && !gateway.is_empty()) {
						// Best effort: store under empty key as global default.
						gateways[""] = gateway;
					}
				}
			}
		}
		next += rtm->rtm_msglen;
	}

	return gateways;
}

godot::String query_primary_dns() {
	SCDynamicStoreRef store = SCDynamicStoreCreate(kCFAllocatorDefault, CFSTR("WifiGD"), nullptr, nullptr);
	if (store == nullptr) {
		return godot::String();
	}

	CFDictionaryRef dns_dict = static_cast<CFDictionaryRef>(
			SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/DNS")));
	CFRelease(store);
	if (dns_dict == nullptr) {
		return godot::String();
	}

	godot::String result;
	const void *servers = CFDictionaryGetValue(dns_dict, kSCPropNetDNSServerAddresses);
	if (servers != nullptr && CFGetTypeID(servers) == CFArrayGetTypeID()) {
		CFArrayRef server_array = static_cast<CFArrayRef>(servers);
		if (CFArrayGetCount(server_array) > 0) {
			const void *first = CFArrayGetValueAtIndex(server_array, 0);
			if (first != nullptr && CFGetTypeID(first) == CFStringGetTypeID()) {
				char buffer[256] = {};
				if (CFStringGetCString(static_cast<CFStringRef>(first), buffer, sizeof(buffer), kCFStringEncodingUTF8)) {
					result = godot::String(buffer);
				}
			}
		}
	}

	CFRelease(dns_dict);
	return result;
}

std::map<godot::String, InterfaceSnapshot> query_interface_snapshots() {
	std::map<godot::String, InterfaceSnapshot> snapshots;

	ifaddrs *ifaddr = nullptr;
	if (getifaddrs(&ifaddr) != 0 || ifaddr == nullptr) {
		return snapshots;
	}

	for (ifaddrs *ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
		if (ifa->ifa_name == nullptr) {
			continue;
		}

		const godot::String name = godot::String(ifa->ifa_name);
		InterfaceSnapshot &snap = snapshots[name];
		snap.name = name;
		snap.is_up = (ifa->ifa_flags & IFF_UP) != 0;
		snap.is_running = (ifa->ifa_flags & IFF_RUNNING) != 0;
		snap.is_loopback = (ifa->ifa_flags & IFF_LOOPBACK) != 0;

		if (snap.is_loopback) {
			snap.type = AdapterType::VIRTUAL;
		} else if (name.begins_with("en") || name.begins_with("eth")) {
			// Refined later with CoreWLAN names.
			if (snap.type == AdapterType::OTHER || snap.type == AdapterType::UNKNOWN) {
				snap.type = AdapterType::ETHERNET;
			}
		} else if (name.begins_with("bridge") || name.begins_with("awdl") || name.begins_with("llw") ||
				name.begins_with("utun") || name.begins_with("lo") || name.begins_with("gif") ||
				name.begins_with("stf") || name.begins_with("ap")) {
			snap.type = AdapterType::VIRTUAL;
		}

		if (ifa->ifa_addr == nullptr) {
			continue;
		}

		if (ifa->ifa_addr->sa_family == AF_LINK) {
			const auto *sdl = reinterpret_cast<const sockaddr_dl *>(ifa->ifa_addr);
			const godot::String mac = mac_from_sockaddr(sdl);
			if (!mac.is_empty()) {
				snap.mac_address = mac;
			}
		} else if (ifa->ifa_addr->sa_family == AF_INET) {
			const godot::String ip = ip_from_sockaddr(ifa->ifa_addr);
			if (!ip.is_empty()) {
				// Prefer IPv4 over any previously captured IPv6.
				snap.ip_address = ip;
			}
		} else if (ifa->ifa_addr->sa_family == AF_INET6) {
			const godot::String ip = ip_from_sockaddr(ifa->ifa_addr);
			if (!ip.is_empty() && snap.ip_address.is_empty()) {
				snap.ip_address = ip;
			}
		}
	}

	freeifaddrs(ifaddr);

	const std::map<godot::String, godot::String> gateways = query_default_gateways();
	const godot::String default_gateway = gateways.count("") ? gateways.at("") : godot::String();
	const godot::String dns = query_primary_dns();

	for (auto &entry : snapshots) {
		if (!default_gateway.is_empty()) {
			entry.second.gateway = default_gateway;
		}
		if (!dns.is_empty()) {
			entry.second.dns_primary = dns;
		}
	}

	// Mark Wi-Fi interfaces via CoreWLAN.
	CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
	if (client != nil) {
		NSArray<CWInterface *> *interfaces = [client interfaces];
		for (CWInterface *iface in interfaces) {
			const godot::String name = nsstring_to_godot(iface.interfaceName);
			if (name.is_empty()) {
				continue;
			}
			InterfaceSnapshot &snap = snapshots[name];
			snap.name = name;
			snap.type = AdapterType::WIFI;
			if (snap.mac_address.is_empty()) {
				snap.mac_address = nsstring_to_godot(iface.hardwareAddress);
			}
		}
	}

	return snapshots;
}

WifiNetwork network_from_cw(CWNetwork *network, CWInterface *iface, const godot::String &connected_ssid) {
	WifiNetwork result;
	if (network == nil) {
		return result;
	}

	result.ssid = nsstring_to_godot(network.ssid);
	result.bssid = nsstring_to_godot(network.bssid);
	result.signal_strength = rssi_to_signal_strength(network.rssiValue);
	result.security_type = security_type_from_network(network);
	result.is_secured = network_is_secured(network);
	result.is_connected = !connected_ssid.is_empty() && result.ssid == connected_ssid;
	result.adapter_id = iface != nil ? nsstring_to_godot(iface.interfaceName) : godot::String();

	CWChannel *channel = network.wlanChannel;
	result.channel = channel_number_from_cw(channel);
	result.frequency_mhz = frequency_from_cw_channel(channel);
	result.band = band_from_cw_channel(channel);
	if (result.band.is_empty() && result.frequency_mhz > 0) {
		frequency_to_band_and_channel(result.frequency_mhz, result.channel, result.band);
	}

	return result;
}

} // namespace

void NetworkBackendMacOS::set_error(const godot::String &message) {
	last_error = message;
}

bool NetworkBackendMacOS::is_wifi_enabled() {
	CWInterface *iface = default_wifi_interface();
	if (iface == nil) {
		set_error("No Wi-Fi interface available.");
		return false;
	}
	last_error = "";
	return iface.powerOn;
}

bool NetworkBackendMacOS::set_wifi_enabled(bool enabled) {
	godot::String resolve_error;
	CWInterface *iface = resolve_wifi_interface("", resolve_error);
	if (iface == nil) {
		set_error(resolve_error);
		return false;
	}

	if (static_cast<bool>(iface.powerOn) == enabled) {
		last_error = "";
		return true;
	}

	NSError *error = nil;
	const BOOL ok = [iface setPower:enabled error:&error];
	if (!ok) {
		log_nserror(enabled ? "Enable Wi-Fi" : "Disable Wi-Fi", error);
		set_error(describe_nserror(error, enabled ? "Failed to enable Wi-Fi radio." : "Failed to disable Wi-Fi radio."));
		return false;
	}

	last_error = "";
	return true;
}

WifiRadioState NetworkBackendMacOS::get_wifi_radio_state() {
	WifiRadioState state;
	CWInterface *iface = default_wifi_interface();
	if (iface == nil) {
		state.permission = "unknown";
		state.can_toggle = false;
		return state;
	}

	state.software_enabled = iface.powerOn;
	// macOS does not expose a clean software-vs-hardware split like NetworkManager.
	// Treat the radio as hardware-available when an interface exists.
	state.hardware_enabled = true;
	state.enabled = state.software_enabled && state.hardware_enabled;
	state.can_toggle = true;
	state.permission = "unknown";
	last_error = "";
	return state;
}

std::vector<WifiNetwork> NetworkBackendMacOS::scan_wifi_networks(const godot::String &adapter_id) {
	std::vector<WifiNetwork> networks;

	godot::String resolve_error;
	CWInterface *iface = resolve_wifi_interface(adapter_id, resolve_error);
	if (iface == nil) {
		set_error(resolve_error);
		return networks;
	}

	if (!iface.powerOn) {
		set_error("Wi-Fi radio is disabled.");
		return networks;
	}

	godot::String location_error;
	if (!ensure_location_authorization_for_wifi(location_error)) {
		set_error(location_error);
		return networks;
	}

	NSError *error = nil;
	NSSet<CWNetwork *> *found = [iface scanForNetworksWithName:nil includeHidden:YES error:&error];
	if (found == nil) {
		log_nserror("Wi-Fi scan", error);
		set_error(describe_nserror(error,
				"Wi-Fi scan failed. Enable Location Services for this app if prompted."));
		return networks;
	}

	const godot::String connected_ssid = nsstring_to_godot(iface.ssid);
	networks.reserve(static_cast<size_t>(found.count));
	for (CWNetwork *network in found) {
		WifiNetwork entry = network_from_cw(network, iface, connected_ssid);
		if (entry.ssid.is_empty()) {
			continue;
		}
		networks.push_back(entry);
	}

	std::sort(networks.begin(), networks.end(), [](const WifiNetwork &a, const WifiNetwork &b) {
		return a.signal_strength > b.signal_strength;
	});

	if (networks.empty()) {
		// Modern macOS often returns an empty set (not an NSError) when Location is off.
		set_error("No Wi-Fi networks found. On macOS, enable Location Services for Godot/your app to scan SSIDs.");
	} else {
		last_error = "";
	}
	return networks;
}

bool NetworkBackendMacOS::connect_to_wifi(
		const godot::String &ssid,
		const godot::String &password,
		const godot::String &adapter_id) {
	if (ssid.is_empty()) {
		set_error("SSID is required.");
		return false;
	}

	godot::String resolve_error;
	CWInterface *iface = resolve_wifi_interface(adapter_id, resolve_error);
	if (iface == nil) {
		set_error(resolve_error);
		return false;
	}

	if (!iface.powerOn) {
		set_error("Wi-Fi radio is disabled.");
		return false;
	}

	// Fast path: already associated with the requested SSID.
	if (nsstring_to_godot(iface.ssid) == ssid) {
		last_error = "";
		return true;
	}

	godot::String location_error;
	if (!ensure_location_authorization_for_wifi(location_error)) {
		// Connect can still work for known networks, but finding APs needs Location.
		log_to_console("[WifiGD] Location not authorized before connect: " + location_error);
	}

	NSError *scan_error = nil;
	NSString *target_ssid = godot_to_nsstring(ssid);
	NSSet<CWNetwork *> *found = [iface scanForNetworksWithName:target_ssid error:&scan_error];
	if (found == nil || found.count == 0) {
		// Fall back to full scan and match SSID client-side.
		if (found == nil) {
			log_nserror("Wi-Fi scan for connect", scan_error);
		}
		found = [iface scanForNetworksWithName:nil error:&scan_error];
	}

	CWNetwork *best = nil;
	if (found != nil) {
		for (CWNetwork *network in found) {
			if (network.ssid == nil || ![network.ssid isEqualToString:target_ssid]) {
				continue;
			}
			if (best == nil || network.rssiValue > best.rssiValue) {
				best = network;
			}
		}
	}

	if (best == nil) {
		log_nserror("Find network for connect", scan_error);
		set_error(describe_nserror(scan_error, "Network not found. Scan again and retry."));
		return false;
	}

	NSString *pass = password.is_empty() ? nil : godot_to_nsstring(password);
	NSError *assoc_error = nil;
	const BOOL ok = [iface associateToNetwork:best password:pass error:&assoc_error];
	if (!ok) {
		log_nserror("Connect to Wi-Fi", assoc_error);
		set_error(describe_nserror(assoc_error, vformat("Failed to connect to '%s'.", ssid)));
		return false;
	}

	// Confirm association. DHCP can lag; association is enough for CONNECTED-ish success.
	if (nsstring_to_godot(iface.ssid) != ssid) {
		// Give the stack a brief moment to publish the SSID.
		for (int i = 0; i < 20; i++) {
			[NSThread sleepForTimeInterval:0.15];
			if (nsstring_to_godot(iface.ssid) == ssid) {
				break;
			}
		}
	}

	if (nsstring_to_godot(iface.ssid) != ssid) {
		set_error(vformat("Association to '%s' did not complete.", ssid));
		return false;
	}

	last_error = "";
	return true;
}

bool NetworkBackendMacOS::disconnect_from_wifi(const godot::String &adapter_id) {
	godot::String resolve_error;
	CWInterface *iface = resolve_wifi_interface(adapter_id, resolve_error);
	if (iface == nil) {
		set_error(resolve_error);
		return false;
	}

	[iface disassociate];
	last_error = "";
	return true;
}

ConnectivityInfo NetworkBackendMacOS::get_connectivity_info() {
	ConnectivityInfo info;

	CWInterface *iface = default_wifi_interface();
	if (iface == nil) {
		return info;
	}

	// SSID may be empty even when associated if Location Services are denied.
	// serviceActive / station mode + interface addressing are more reliable signals.
	const godot::String ssid = nsstring_to_godot(iface.ssid);
	const bool service_active = iface.serviceActive;
	const bool station_mode = iface.interfaceMode == kCWInterfaceModeStation;

	const godot::String iface_name = nsstring_to_godot(iface.interfaceName);
	const auto snapshots = query_interface_snapshots();
	const auto it = snapshots.find(iface_name);
	const bool has_iface_ip = it != snapshots.end() && !it->second.ip_address.is_empty();

	// Prefer serviceActive (participating in a network). SSID alone is gated by Location.
	// Fall back to station-mode + assigned IP when privacy hides the SSID.
	const bool associated = service_active || !ssid.is_empty() ||
			(station_mode && has_iface_ip && it->second.is_running);

	if (associated) {
		info.state = ConnectionState::CONNECTED;
		info.is_wifi_connected = true;
		info.connected_ssid = ssid; // may be blank without Location permission
	} else {
		info.state = ConnectionState::DISCONNECTED;
		info.is_wifi_connected = false;
	}

	if (info.is_wifi_connected && it != snapshots.end()) {
		info.local_ip = it->second.ip_address;
		info.gateway = it->second.gateway;
		info.dns_primary = it->second.dns_primary;
	}

	info.has_internet = info.is_wifi_connected && !info.local_ip.is_empty();
	last_error = "";
	return info;
}

std::vector<NetworkAdapter> NetworkBackendMacOS::get_network_adapters() {
	std::vector<NetworkAdapter> adapters;
	const auto snapshots = query_interface_snapshots();

	// Prefer CoreWLAN interfaces first so the default Wi-Fi adapter is easy to find.
	CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
	std::vector<godot::String> wifi_names;
	if (client != nil) {
		for (CWInterface *iface in [client interfaces]) {
			const godot::String name = nsstring_to_godot(iface.interfaceName);
			if (!name.is_empty()) {
				wifi_names.push_back(name);
			}
		}
	}

	auto push_adapter = [&](const InterfaceSnapshot &snap) {
		// Skip pure link-local virtual noise unless it has a real address and is up.
		if (snap.type == AdapterType::VIRTUAL && snap.ip_address.is_empty() && !snap.is_loopback) {
			if (snap.name.begins_with("awdl") || snap.name.begins_with("llw") ||
					snap.name.begins_with("gif") || snap.name.begins_with("stf") ||
					snap.name.begins_with("ap")) {
				return;
			}
		}

		NetworkAdapter adapter;
		adapter.id = snap.name;
		adapter.name = snap.name;
		adapter.description = snap.name;
		adapter.mac_address = snap.mac_address;
		adapter.ip_address = snap.ip_address;
		adapter.gateway = snap.gateway;
		adapter.dns_primary = snap.dns_primary;
		adapter.type = snap.type;
		adapter.is_up = snap.is_up;
		adapter.is_connected = snap.is_up && snap.is_running && !snap.ip_address.is_empty();
		adapters.push_back(adapter);
	};

	std::map<godot::String, bool> seen;
	for (const godot::String &name : wifi_names) {
		const auto it = snapshots.find(name);
		if (it != snapshots.end()) {
			push_adapter(it->second);
			seen[name] = true;
		} else {
			InterfaceSnapshot snap;
			snap.name = name;
			snap.type = AdapterType::WIFI;
			push_adapter(snap);
			seen[name] = true;
		}
	}

	for (const auto &entry : snapshots) {
		if (seen[entry.first]) {
			continue;
		}
		// Keep ethernet and other useful adapters; skip empty down virtuals.
		const InterfaceSnapshot &snap = entry.second;
		if (snap.type == AdapterType::VIRTUAL && !snap.is_loopback && snap.ip_address.is_empty()) {
			continue;
		}
		if (!snap.is_up && snap.ip_address.is_empty() && snap.type != AdapterType::WIFI &&
				snap.type != AdapterType::ETHERNET) {
			continue;
		}
		push_adapter(snap);
	}

	if (adapters.empty()) {
		set_error("No network adapters found.");
	} else {
		last_error = "";
	}
	return adapters;
}

godot::String NetworkBackendMacOS::get_last_error() const {
	return last_error;
}

} // namespace wifigd
