#pragma once

// GetNetworkParams: DNS хоста. На Android DNS берётся из настроек системы (передаёт приложение), иначе 8.8.8.8
#include <cstdint>

struct IP_ADDRESS_STRING { char String[16]; };
struct IP_ADDR_STRING { IP_ADDR_STRING* Next; IP_ADDRESS_STRING IpAddress; IP_ADDRESS_STRING IpMask; uint32_t Context; };
struct FIXED_INFO { char HostName[132]; char DomainName[132]; IP_ADDR_STRING* CurrentDnsServer; IP_ADDR_STRING DnsServerList; };

unsigned long GetNetworkParams(FIXED_INFO* info, uint32_t* size);
