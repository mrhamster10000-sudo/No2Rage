# MOBIN NETWORK SUITE

All-in-One Windows Network Monitoring, Diagnostics & Management Tool

> **Status:** Early development. An initial PowerShell-based prototype is underway; the full native Windows desktop suite (C# / .NET 8) is part of the roadmap.

## Overview
MOBIN NETWORK SUITE is an open-source Windows networking utility designed to unify monitoring, troubleshooting, one-click repair, and adapter management into a single lightweight workflow.

## Current Prototype (PowerShell)
- Basic connectivity checks and diagnostic command wrappers
- Foundational structure for future modular expansion

## Planned Features & Roadmap
- **Real-Time Network Monitoring:** Multi-target ping, latency, jitter, packet loss, uptime/downtime tracking, and live charts.
- **Network Repair Center:** Guided/confirmed wrappers for DNS flush, IP release/renew, Winsock reset, TCP/IP reset, ARP cache clearing, and adapter restarts.
- **Advanced Diagnostics:** Ping, Traceroute, Pathping, NSLookup, IPConfig, Netstat, DNS lookup, port checks, and gateway diagnostics.
- **Internet & IP Info:** Public/local IP detection, ISP/geolocation details, DNS server info, and change alerts.
- **Adapter & Profile Manager:** Ethernet/Wi-Fi controls, DNS profiles, and backup/restore of network settings.
- **Analytics & Automation:** CSV/JSON exports, outage history, scheduled tests, tray integration, and custom commands.
- **Extended Utilities:** DNS benchmark/switcher, speed test integration, LAN discovery, and gaming stability checks.

## Technical Direction
- Target desktop stack: **C# / .NET 8** with native Windows UI (no Electron).
- Safety first: Explicit admin checks, confirmation prompts for disruptive resets, and logs.

## License
MIT License 
