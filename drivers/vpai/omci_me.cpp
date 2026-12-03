// G.988 clause 9 managed entities the virtual chip translates between binary
// OMCI and the simulator's JSON envelope. Attribute names are the envelope's
// keys; indices, sizes and access follow the ME definitions.
#include "omci_codec.h"

#include <algorithm>

namespace vpai::omci {
namespace {

const std::vector<MeDef>& table() {
    static const std::vector<MeDef> t = {
        {2, "ONU-Data", {
            {1, "mib_data_sync", Kind::Uint, 1, kR | kW},
        }},
        {6, "Circuit Pack", {
            {1, "type", Kind::Uint, 1, kR | kSbc},
            {2, "number_of_ports", Kind::Uint, 1, kR},
            {3, "serial_number", Kind::String, 8, kR},
            {4, "version", Kind::String, 14, kR},
            {5, "vendor_id", Kind::String, 4, kR},
            {6, "administrative_state", Kind::Uint, 1, kR | kW},
            {7, "operational_state", Kind::Uint, 1, kR},
            {8, "bridged_or_ip_ind", Kind::Uint, 1, kR | kW},
            {9, "equipment_id", Kind::String, 20, kR},
            {10, "card_configuration", Kind::Uint, 1, kR | kSbc},
            {11, "total_tcont_buffer_number", Kind::Uint, 1, kR},
            {12, "total_priority_queue_number", Kind::Uint, 1, kR},
            {13, "total_traffic_scheduler_number", Kind::Uint, 1, kR},
            {14, "power_shed_override", Kind::Uint, 4, kR | kW},
        }},
        {7, "Software Image", {
            {1, "version", Kind::String, 14, kR},
            {2, "is_committed", Kind::Uint, 1, kR},
            {3, "is_active", Kind::Uint, 1, kR},
            {4, "is_valid", Kind::Uint, 1, kR},
            {5, "product_code", Kind::String, 25, kR},
            {6, "image_hash", Kind::Bytes, 16, kR},
        }},
        {11, "PPTP Ethernet UNI", {
            {1, "expected_type", Kind::Uint, 1, kR | kW},
            {2, "sensed_type", Kind::Uint, 1, kR},
            {3, "auto_detection_configuration", Kind::Uint, 1, kR | kW},
            {4, "ethernet_loopback_configuration", Kind::Uint, 1, kR | kW},
            {5, "administrative_state", Kind::Uint, 1, kR | kW},
            {6, "operational_state", Kind::Uint, 1, kR},
            {7, "configuration_ind", Kind::Uint, 1, kR},
            {8, "max_frame_size", Kind::Uint, 2, kR | kW},
            {9, "dte_dce_ind", Kind::Uint, 1, kR | kW},
            {10, "pause_time", Kind::Uint, 2, kR | kW},
            {11, "bridged_or_ip_ind", Kind::Uint, 1, kR | kW},
            {12, "arc", Kind::Uint, 1, kR | kW},
            {13, "arc_interval", Kind::Uint, 1, kR | kW},
        }},
        {16, "PhysicalPathTerminationPointOnt", {
            {1, "operational_state", Kind::Uint, 1, kR},
        }},
        {45, "MAC Bridge Service Profile", {
            {1, "spanning_tree_ind", Kind::Uint, 1, kR | kW | kSbc},
            {2, "learning_ind", Kind::Uint, 1, kR | kW | kSbc},
            {3, "port_bridging_ind", Kind::Uint, 1, kR | kW | kSbc},
            {4, "priority", Kind::Uint, 2, kR | kW | kSbc},
            {5, "max_age", Kind::Uint, 2, kR | kW | kSbc},
            {6, "hello_time", Kind::Uint, 2, kR | kW | kSbc},
            {7, "forward_delay", Kind::Uint, 2, kR | kW | kSbc},
            {8, "unknown_mac_address_discard", Kind::Uint, 1, kR | kW | kSbc},
            {9, "mac_learning_depth", Kind::Uint, 1, kR | kW | kSbc},
        }},
        {47, "MAC Bridge Port Configuration Data", {
            {1, "bridge_id_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {2, "port_num", Kind::Uint, 1, kR | kW | kSbc},
            {3, "tp_type", Kind::Uint, 1, kR | kW | kSbc},
            {4, "tp_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {5, "port_priority", Kind::Uint, 2, kR | kW | kSbc},
            {6, "port_path_cost", Kind::Uint, 2, kR | kW | kSbc},
            {7, "port_spanning_tree_ind", Kind::Uint, 1, kR | kW | kSbc},
            {8, "encapsulation_methods", Kind::Uint, 1, kR | kW | kSbc},
            {9, "lan_fcs_ind", Kind::Uint, 1, kR | kW | kSbc},
        }},
        {84, "VLAN Tagging Filter Data", {
            {1, "vlan_filter_list", Kind::Bytes, 24, kR | kW | kSbc},
            {2, "forward_operation", Kind::Uint, 1, kR | kW | kSbc},
            {3, "number_of_entries", Kind::Uint, 1, kR | kW | kSbc},
        }},
        {105, "PON IF Line Cardholder", {
            {1, "actual_type", Kind::Uint, 1, kR},
            {2, "expected_type", Kind::Uint, 1, kR | kW},
            {3, "expected_port_count", Kind::Uint, 1, kR | kW},
            {4, "expected_equipment_id", Kind::String, 20, kR | kW},
            {5, "actual_equipment_id", Kind::String, 20, kR},
            {6, "protection_profile_pointer", Kind::Uint, 2, kR | kW},
            {7, "invoke_protection_switch", Kind::Uint, 1, kR | kW},
            {8, "alarm_reporting_control", Kind::Uint, 1, kR | kW},
        }},
        {106, "PON IF Line Card", {
            {1, "card_type", Kind::Uint, 1, kR | kSbc},
            {2, "protection_role", Kind::Uint, 1, kR | kW | kSbc},
            {3, "operational_state", Kind::Uint, 1, kR},
            {4, "card_status", Kind::Uint, 1, kR},
            {5, "active_or_standby_status", Kind::Uint, 1, kR},
            {6, "current_switching_status", Kind::Uint, 1, kR},
        }},
        {130, "IEEE 802.1p Mapper Service Profile", {
            {1, "tp_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {2, "interwork_tp_pointer_for_p_bit_priority_0", Kind::Uint, 2, kR | kW | kSbc},
            {3, "interwork_tp_pointer_for_p_bit_priority_1", Kind::Uint, 2, kR | kW | kSbc},
            {4, "interwork_tp_pointer_for_p_bit_priority_2", Kind::Uint, 2, kR | kW | kSbc},
            {5, "interwork_tp_pointer_for_p_bit_priority_3", Kind::Uint, 2, kR | kW | kSbc},
            {6, "interwork_tp_pointer_for_p_bit_priority_4", Kind::Uint, 2, kR | kW | kSbc},
            {7, "interwork_tp_pointer_for_p_bit_priority_5", Kind::Uint, 2, kR | kW | kSbc},
            {8, "interwork_tp_pointer_for_p_bit_priority_6", Kind::Uint, 2, kR | kW | kSbc},
            {9, "interwork_tp_pointer_for_p_bit_priority_7", Kind::Uint, 2, kR | kW | kSbc},
            {10, "unmarked_frame_option", Kind::Uint, 1, kR | kW | kSbc},
            {11, "dscp_to_p_bit_mapping", Kind::Bytes, 24, kR | kW},
            {12, "default_p_bit_assumption", Kind::Uint, 1, kR | kW | kSbc},
            {13, "tp_type", Kind::Uint, 1, kR | kW | kSbc},
        }},
        {134, "IP Host Config Data", {
            {1, "ip_options", Kind::Uint, 1, kR | kW},
            {2, "mac_address", Kind::Bytes, 6, kR},
            {3, "onu_identifier", Kind::String, 25, kR | kW},
            {4, "ip_address", Kind::Uint, 4, kR | kW},
            {5, "mask", Kind::Uint, 4, kR | kW},
            {6, "gateway", Kind::Uint, 4, kR | kW},
            {7, "primary_dns", Kind::Uint, 4, kR | kW},
            {8, "secondary_dns", Kind::Uint, 4, kR | kW},
            {9, "current_address", Kind::Uint, 4, kR},
            {10, "current_mask", Kind::Uint, 4, kR},
            {11, "current_gateway", Kind::Uint, 4, kR},
            {12, "current_primary_dns", Kind::Uint, 4, kR},
            {13, "current_secondary_dns", Kind::Uint, 4, kR},
            {14, "domain_name", Kind::String, 25, kR},
            {15, "host_name", Kind::String, 25, kR},
        }},
        {167, "File Transfer Control", {
            {1, "request_type", Kind::Uint, 1, kR | kW},
            {2, "file_instance", Kind::Uint, 2, kR | kW},
            {3, "file_pointer", Kind::Uint, 2, kR | kW},
            {4, "file_size", Kind::Uint, 4, kR | kW},
            {5, "file_url", Kind::String, 200, kR | kW},
            {6, "command_status", Kind::Uint, 1, kR},
        }},
        {171, "Extended VLAN Tagging Operation Cfg", {
            {1, "association_type", Kind::Uint, 1, kR | kW | kSbc},
            {2, "received_frame_vlan_tagging_operation_table_max_size", Kind::Uint, 2, kR},
            {3, "input_tpid", Kind::Uint, 2, kR | kW},
            {4, "output_tpid", Kind::Uint, 2, kR | kW},
            {5, "downstream_mode", Kind::Uint, 1, kR | kW},
            {6, "received_frame_vlan_tagging_operation_table", Kind::Table, 16, kR | kW},
            {7, "associated_me_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {8, "dscp_to_pbit_mapping", Kind::Bytes, 24, kR | kW},
        }},
        {256, "ONT-G", {
            {1, "vendor_id", Kind::String, 4, kR},
            {2, "version", Kind::String, 14, kR},
            {3, "serial_number", Kind::Bytes, 8, kR},
            {4, "traffic_management_option", Kind::Uint, 1, kR},
            {5, "vp_vc_cross_connection_option", Kind::Uint, 1, kR},
            {6, "battery_backup", Kind::Uint, 1, kR | kW},
            {7, "administrative_state", Kind::Uint, 1, kR | kW},
            {8, "operational_state", Kind::Uint, 1, kR},
            {9, "onu_survival_time", Kind::Uint, 1, kR},
            {10, "logical_onu_id", Kind::String, 24, kR},
            {11, "logical_password", Kind::String, 12, kR | kW},
            {12, "credentials_status", Kind::Uint, 1, kR | kW},
        }},
        {257, "ONT-2G", {
            {1, "equipment_id", Kind::String, 20, kR},
            {2, "optical_network_unit_management_and_control_channel_omcc_version", Kind::Uint, 1, kR},
            {3, "vendor_product_code", Kind::Uint, 2, kR},
            {4, "security_capability", Kind::Uint, 1, kR},
            {5, "security_mode", Kind::Uint, 1, kR | kW},
            {6, "total_priority_queue_number", Kind::Uint, 2, kR},
            {7, "total_traffic_scheduler_number", Kind::Uint, 1, kR},
            {8, "mode", Kind::Uint, 1, kR},
            {9, "total_gem_port_number", Kind::Uint, 2, kR},
            {10, "sys_up_time", Kind::Uint, 4, kR},
            {11, "connectivity_capability", Kind::Uint, 2, kR},
            {12, "current_connectivity_mode", Kind::Uint, 1, kR | kW},
            {13, "qos_configuration_flexibility", Kind::Uint, 2, kR},
            {14, "priority_queue_scale_factor", Kind::Uint, 2, kR | kW},
        }},
        {262, "T-CONT", {
            {1, "alloc_id", Kind::Uint, 2, kR | kW},
            {2, "deprecated", Kind::Uint, 2, kR},
            {3, "policy", Kind::Uint, 1, kR | kW},
        }},
        {263, "ANI-G", {
            {1, "sr_indication", Kind::Uint, 1, kR},
            {2, "total_tcont_number", Kind::Uint, 2, kR},
            {3, "gem_block_length", Kind::Uint, 2, kR | kW},
            {4, "piggyback_dba_reporting", Kind::Uint, 1, kR},
            {5, "whole_onu_dba_reporting", Kind::Uint, 1, kR},
            {6, "sf_threshold", Kind::Uint, 1, kR | kW},
            {7, "sd_threshold", Kind::Uint, 1, kR | kW},
            {8, "arc", Kind::Uint, 1, kR | kW},
            {9, "arc_interval", Kind::Uint, 1, kR | kW},
            {10, "optical_signal_level", Kind::Uint, 2, kR},
            {11, "lower_optical_threshold", Kind::Uint, 1, kR | kW},
            {12, "upper_optical_threshold", Kind::Uint, 1, kR | kW},
        }},
        {264, "UNI-G", {
            {1, "configuration_option_status", Kind::Uint, 2, kR | kW},
            {2, "administrative_state", Kind::Uint, 1, kR | kW},
            {3, "management_capability", Kind::Uint, 1, kR},
            {4, "non_omci_management_identifier", Kind::Uint, 2, kR | kW},
            {5, "relay_agent_options", Kind::Uint, 2, kR | kW},
        }},
        {266, "GEM Interworking TP", {
            {1, "gem_port_network_ctp_connectivity_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {2, "interworking_option", Kind::Uint, 1, kR | kW | kSbc},
            {3, "service_profile_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {4, "interworking_termination_point_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {5, "pptp_counter", Kind::Uint, 1, kR},
            {6, "operational_state", Kind::Uint, 1, kR},
            {7, "gal_profile_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {8, "gal_loopback_configuration", Kind::Uint, 1, kR | kW | kSbc},
        }},
        {268, "GEM Port Network CTP", {
            {1, "port_id_value", Kind::Uint, 2, kR | kW | kSbc},
            {2, "tcont_pointer", Kind::Uint, 2, kR | kW | kSbc},
            {3, "direction", Kind::Uint, 1, kR | kW | kSbc},
            {4, "traffic_management_pointer_upstream", Kind::Uint, 2, kR | kW | kSbc},
            {5, "traffic_descriptor_profile_pointer_downstream", Kind::Uint, 2, kR | kW | kSbc},
            {6, "uni_counter", Kind::Uint, 1, kR},
            {7, "priority_queue_pointer_downstream", Kind::Uint, 2, kR | kW | kSbc},
            {8, "encryption_state", Kind::Uint, 1, kR},
            {9, "traffic_descriptor_profile_pointer_upstream", Kind::Uint, 2, kR | kW | kSbc},
            {10, "encryption_key_ring", Kind::Uint, 1, kR | kW | kSbc},
        }},
        {272, "GAL Ethernet Profile", {
            {1, "max_gem_payload_size", Kind::Uint, 2, kR | kW | kSbc},
        }},
        {277, "Priority Queue", {
            {1, "queue_configuration_option", Kind::Uint, 1, kR},
            {2, "maximum_queue_size", Kind::Uint, 2, kR},
            {3, "allocated_queue_size", Kind::Uint, 2, kR | kW},
            {4, "discard_block_counter_reset_interval", Kind::Uint, 2, kR | kW},
            {5, "threshold_value_for_discarded_blocks", Kind::Uint, 2, kR | kW},
            {6, "related_port", Kind::Uint, 4, kR},
            {7, "traffic_scheduler_pointer", Kind::Uint, 2, kR | kW},
            {8, "weight", Kind::Uint, 1, kR | kW},
            {9, "back_pressure_operation", Kind::Uint, 2, kR | kW},
            {10, "back_pressure_time", Kind::Uint, 4, kR | kW},
            {11, "back_pressure_occur_queue_threshold", Kind::Uint, 2, kR | kW},
            {12, "back_pressure_clear_queue_threshold", Kind::Uint, 2, kR | kW},
            {13, "packet_drop_queue_thresholds", Kind::Uint, 8, kR | kW},
        }},
        {278, "Traffic Scheduler", {
            {1, "tcont_pointer", Kind::Uint, 2, kR},
            {2, "traffic_scheduler_pointer", Kind::Uint, 2, kR | kW},
            {3, "policy", Kind::Uint, 1, kR | kW},
            {4, "priority_weight", Kind::Uint, 1, kR | kW},
        }},
        {280, "Traffic Descriptor", {
            {1, "cir", Kind::Uint, 4, kR | kW | kSbc},
            {2, "pir", Kind::Uint, 4, kR | kW | kSbc},
            {3, "cbs", Kind::Uint, 4, kR | kW | kSbc},
            {4, "pbs", Kind::Uint, 4, kR | kW | kSbc},
            {5, "color_mode", Kind::Uint, 1, kR | kW | kSbc},
            {6, "ingress_color_marking", Kind::Uint, 1, kR | kW | kSbc},
            {7, "egress_color_marking", Kind::Uint, 1, kR | kW | kSbc},
            {8, "meter_type", Kind::Uint, 1, kR | kW | kSbc},
        }},
        {312, "GPON PHY PM History Data", {
            {1, "interval_end_time", Kind::Uint, 1, kR},
            {2, "threshold_data_1_2_id", Kind::Uint, 2, kR | kW | kSbc},
            {3, "bip_errors", Kind::Uint, 4, kR},
            {4, "missing_bursts_count", Kind::Uint, 4, kR},
            {5, "errored_bursts_count", Kind::Uint, 4, kR},
            {6, "physical_layer_oam_message_received", Kind::Uint, 4, kR},
            {7, "encrypted_received", Kind::Uint, 4, kR},
        }},
        {313, "GPON PHY PM History Data 2", {
            {1, "interval_end_time", Kind::Uint, 1, kR},
            {2, "threshold_data_1_2_id", Kind::Uint, 2, kR | kW | kSbc},
            {3, "psbd_hec_errors", Kind::Uint, 4, kR},
            {4, "xgtc_hec_errors", Kind::Uint, 4, kR},
            {5, "uncorrectable_words", Kind::Uint, 4, kR},
            {6, "fec_corrected_bytes", Kind::Uint, 4, kR},
            {7, "fec_corrected_codewords", Kind::Uint, 4, kR},
            {8, "total_received_words", Kind::Uint, 4, kR},
        }},
        {332, "EnhancedSecurityControl", {
            {1, "olt_crypto_capabilities", Kind::Bytes, 16, kR | kW},
            {2, "olt_random_challenge_table", Kind::Bytes, 17, kR | kW},
            {3, "olt_challenge_status", Kind::Uint, 1, kR | kW},
            {4, "onu_selected_crypto_capabilities", Kind::Uint, 1, kR},
            {5, "onu_random_challenge_table", Kind::Bytes, 16, kR},
            {6, "onu_authentication_result_table", Kind::Bytes, 16, kR},
            {7, "olt_authentication_result_table", Kind::Bytes, 17, kR | kW},
            {8, "olt_result_status", Kind::Uint, 1, kR | kW},
            {9, "onu_authentication_status", Kind::Uint, 1, kR},
            {10, "master_session_key_name", Kind::Bytes, 16, kR},
            {11, "broadcast_key_table", Kind::Bytes, 18, kR | kW},
            {12, "effective_key_length", Kind::Uint, 2, kR},
        }},
        {441, "ONU3-G", {
            {1, "flags", Kind::Uint, 1, kR | kW},
            {2, "power_reduction_management_capability", Kind::Uint, 1, kR},
            {3, "power_reduction_management_mode", Kind::Uint, 1, kR | kW},
            {4, "psm_config_data", Kind::Bytes, 6, kR | kW},
            {5, "energy_consumed", Kind::Uint, 4, kR},
            {6, "power_class", Kind::Uint, 1, kR | kW},
            {7, "pon_interface_type", Kind::Uint, 1, kR},
        }},
    };
    return t;
}

}  // namespace

const AttrDef* MeDef::attr(std::uint8_t index) const {
    for (const auto& a : attrs)
        if (a.index == index) return &a;
    return nullptr;
}

const AttrDef* MeDef::attr(const std::string& n) const {
    for (const auto& a : attrs)
        if (n == a.name) return &a;
    return nullptr;
}

const MeDef* find_me(std::uint16_t cls) {
    const auto& t = table();
    auto it = std::find_if(t.begin(), t.end(), [&](const MeDef& m) { return m.cls == cls; });
    return it == t.end() ? nullptr : &*it;
}

}  // namespace vpai::omci
