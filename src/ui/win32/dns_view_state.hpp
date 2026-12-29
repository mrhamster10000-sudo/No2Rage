#pragma once

#include "mnm/app/dns_catalog.hpp"
#include "mnm/app/dns_types.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace mnm::ui::win32 {
inline constexpr std::size_t dns_catalog_page_size = 5;

enum class DnsCatalogFilter { All, General, Family, Secure, Custom };
enum class DnsProtocolFilter { All, Ipv4, Ipv6 };

struct DnsAdapterOptionUi {
    std::string guid;
    std::wstring name;
    std::wstring description;
    std::wstring status;
    std::wstring guid_text;
    bool is_up = false;
};

struct DnsCurrentConfigUi {
    bool ok = false;
    std::wstring mode;
    std::wstring servers;
    std::wstring error;
};

struct DnsSelectionUi {
    bool active = false;
    bool automatic = false;
    std::string entry_id;
    std::wstring label;
    std::wstring primary;
    std::wstring secondary;
    std::wstring warning;
};

struct DnsCatalogRowUi {
    std::string id;
    std::wstring name;
    std::wstring category;
    std::wstring protocol;
    std::wstring primary;
    std::wstring secondary;
    bool built_in = false;
    bool overridden = false;
    bool warning = false;
    std::wstring warning_text;
};

struct DnsConfirmationUi {
    bool active = false;
    bool restore = false;
    std::string adapter_guid;
    std::wstring adapter_name;
    std::wstring protocols;
    std::wstring new_servers;
    std::wstring previous_servers;
    std::wstring warning;
};

struct DnsFormUi {
    bool open = false;
    bool editing = false;
    bool editing_builtin = false;
    std::string edit_id;
    std::wstring name;
    DnsProtocol protocol = DnsProtocol::Ipv4;
    std::wstring primary;
    std::wstring secondary;
    int focus = 0;  // 1 = name, 2 = primary, 3 = secondary
    std::wstring error;
};

struct DnsUiState {
    bool initialized = false;

    // Adapter selection and current configuration.
    bool adapters_loading = false;
    bool adapters_loaded = false;
    std::vector<DnsAdapterOptionUi> adapters;
    std::string selected_adapter_guid;
    bool adapter_dropdown_open = false;
    std::size_t adapter_dropdown_offset = 0;
    std::wstring adapters_error;
    bool dns_loading = false;
    DnsCurrentConfigUi current_ipv4;
    DnsCurrentConfigUi current_ipv6;
    bool has_rollback_ipv4 = false;
    bool has_rollback_ipv6 = false;

    // Catalog display (already filtered, paged by the view).
    std::vector<DnsCatalogRowUi> catalog_rows;
    std::size_t catalog_page = 0;
    std::size_t catalog_page_count = 1;
    std::string selected_catalog_id;
    DnsCatalogFilter category_filter = DnsCatalogFilter::All;
    DnsProtocolFilter protocol_filter = DnsProtocolFilter::All;
    std::wstring search;
    bool search_focus = false;

    // Apply selections, kept separately for each protocol.
    DnsSelectionUi ipv4_selection;
    DnsSelectionUi ipv6_selection;

    // Explicit confirmation and custom-entry form overlays.
    DnsConfirmationUi confirmation;
    DnsFormUi form;

    // Operation states shown on the DNS page.
    bool operation_busy = false;
    std::wstring operation_message;
    bool operation_error = false;
    bool operation_success = false;
    bool flush_busy = false;
    std::wstring flush_message;
    bool flush_error = false;
    bool flush_success = false;
    std::wstring catalog_message;
    bool catalog_message_error = false;
};
}  // namespace mnm::ui::win32
