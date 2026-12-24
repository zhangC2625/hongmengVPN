/* Minimal no-op stubs for optional picoquic modules omitted to keep
 * libnativecore.so small, zero-OpenSSL, and zero-log. */
#include <stddef.h>
#include <stdint.h>

#include "picoquic.h"
#include "picoquic_internal.h"
#include "picoquic_unified_log.h"

void picoquic_ptls_minicrypto_load(int unload) { (void)unload; }

/* Unified log no-ops (logging is disabled in nativecore). */
void picoquic_log_close_logs(picoquic_quic_t* quic) { (void)quic; }
void picoquic_log_app_message(picoquic_cnx_t* cnx, const char* fmt, ...) { (void)cnx; (void)fmt; }
void picoquic_log_context_free_app_message(picoquic_quic_t* quic, const picoquic_connection_id_t* cid, const char* fmt, ...) {
    (void)quic; (void)cid; (void)fmt;
}
void picoquic_log_pdu(picoquic_cnx_t* cnx, int receiving, uint64_t current_time,
    const struct sockaddr* addr_peer, const struct sockaddr* addr_local,
    size_t packet_length, uint64_t unique_path_id, unsigned char ecn) {
    (void)cnx; (void)receiving; (void)current_time; (void)addr_peer; (void)addr_local;
    (void)packet_length; (void)unique_path_id; (void)ecn;
}
void picoquic_log_packet(picoquic_cnx_t* cnx, picoquic_path_t* path_x, int receiving, uint64_t current_time,
    struct st_picoquic_packet_header_t* ph, const uint8_t* bytes, size_t bytes_max) {
    (void)cnx; (void)path_x; (void)receiving; (void)current_time; (void)ph; (void)bytes; (void)bytes_max;
}
void picoquic_log_dropped_packet(picoquic_cnx_t* cnx, picoquic_path_t* path_x,
    struct st_picoquic_packet_header_t* ph, size_t packet_size, int err, uint8_t* raw_data, uint64_t current_time) {
    (void)cnx; (void)path_x; (void)ph; (void)packet_size; (void)err; (void)raw_data; (void)current_time;
}
void picoquic_log_buffered_packet(picoquic_cnx_t* cnx, picoquic_path_t* path_x,
    picoquic_packet_type_enum ptype, uint64_t current_time) {
    (void)cnx; (void)path_x; (void)ptype; (void)current_time;
}
void picoquic_log_outgoing_packet(picoquic_cnx_t* cnx, picoquic_path_t* path_x,
    uint8_t* bytes, uint64_t sequence_number, size_t pn_length, size_t length,
    uint8_t* send_buffer, size_t send_length, uint64_t current_time) {
    (void)cnx; (void)path_x; (void)bytes; (void)sequence_number; (void)pn_length;
    (void)length; (void)send_buffer; (void)send_length; (void)current_time;
}
void picoquic_log_packet_lost(picoquic_cnx_t* cnx, picoquic_path_t* path_x,
    picoquic_packet_type_enum ptype, uint64_t sequence_number, char const* trigger,
    picoquic_connection_id_t* dcid, size_t packet_size, uint64_t current_time) {
    (void)cnx; (void)path_x; (void)ptype; (void)sequence_number; (void)trigger;
    (void)dcid; (void)packet_size; (void)current_time;
}
void picoquic_log_negotiated_alpn(picoquic_cnx_t* cnx, int is_local,
    uint8_t const* sni, size_t sni_len, uint8_t const* alpn, size_t alpn_len,
    const ptls_iovec_t* alpn_list, size_t alpn_count) {
    (void)cnx; (void)is_local; (void)sni; (void)sni_len; (void)alpn; (void)alpn_len;
    (void)alpn_list; (void)alpn_count;
}
void picoquic_log_transport_extension(picoquic_cnx_t* cnx, int is_local, size_t param_length, uint8_t* params) {
    (void)cnx; (void)is_local; (void)param_length; (void)params;
}
void picoquic_log_tls_ticket(picoquic_cnx_t* cnx, uint8_t* ticket, uint16_t ticket_length) {
    (void)cnx; (void)ticket; (void)ticket_length;
}
void picoquic_log_new_connection(picoquic_cnx_t* cnx) { (void)cnx; }
void picoquic_log_close_connection(picoquic_cnx_t* cnx) { (void)cnx; }
void picoquic_log_cc_dump(picoquic_cnx_t* cnx, uint64_t current_time) { (void)cnx; (void)current_time; }
void picoquic_log_flush(picoquic_cnx_t* cnx) { (void)cnx; }
void picoquic_log_error_packet(picoquic_quic_t* quic, size_t length, int ret) {
    (void)quic; (void)length; (void)ret;
}
void picoquic_log_quic_pdu_err(picoquic_quic_t* quic, int receiving, uint64_t current_time,
    uint64_t cid64, const struct sockaddr* addr_peer, const struct sockaddr* addr_local, size_t packet_length) {
    (void)quic; (void)receiving; (void)current_time; (void)cid64;
    (void)addr_peer; (void)addr_local; (void)packet_length;
}
void picoquic_log_prefix_initial_cid64(picoquic_quic_t* quic, uint64_t cid64, const char* fmt, ...) {
    (void)quic; (void)cid64; (void)fmt;
}
int picoquic_log_text_init(picoquic_quic_t* quic, char const* file_name) {
    (void)quic; (void)file_name; return 0;
}
void picoquic_log_text_free(picoquic_quic_t* quic) { (void)quic; }
int picoquic_register_log_functions(picoquic_quic_t* quic, picoquic_unified_logging_t* fns, void* params) {
    (void)quic; (void)fns; (void)params; return 0;
}
void* picoquic_get_log_params(picoquic_quic_t* quic, picoquic_unified_logging_t* fns) {
    (void)quic; (void)fns; return NULL;
}
void picoquic_perflog_free(picoquic_quic_t* quic) { (void)quic; }
void picoquic_perflog_write(picoquic_cnx_t* cnx, int is_server) { (void)cnx; (void)is_server; }
void picoquic_perflog_set_fd(picoquic_quic_t* quic, int fd) { (void)quic; (void)fd; }
void picoquic_log_prefix_initial_cid64_v(picoquic_quic_t* quic, uint64_t cid64, const char* fmt, va_list vargs) {
    (void)quic; (void)cid64; (void)fmt; (void)vargs;
}
void picoquic_log_picotls_ticket(picoquic_quic_t* quic, picoquic_connection_id_t cnx_id,
    uint8_t* ticket, uint16_t ticket_length) {
    (void)quic; (void)cnx_id; (void)ticket; (void)ticket_length;
}
void picoquic_log_quic_pdu(picoquic_quic_t* quic, int receiving, uint64_t current_time,
    uint64_t cid64, const struct sockaddr* addr_peer, const struct sockaddr* addr_local, size_t packet_length) {
    (void)quic; (void)receiving; (void)current_time; (void)cid64;
    (void)addr_peer; (void)addr_local; (void)packet_length;
}
void picoquic_release_quic_ech_ctx(picoquic_quic_t* quic) { (void)quic; }
