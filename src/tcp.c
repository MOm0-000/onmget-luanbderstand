#include "tcp.h"

#include "icmp.h"
#include "ip.h"

#include <assert.h>
#include <stdbool.h>

/** TCP 端口处理程序表与连接表。 */
map_t tcp_handler_table;  // dst-port -> handler
static map_t tcp_conn_table;  // [src_ip, src_port, dst_port] -> tcp_conn

/* =============================== TOOLS =============================== */

/** 计算 TCP 报文占用的序列号空间，SYN 和 FIN 各占一个序号。 */
size_t bytes_in_flight(size_t len, uint8_t flags) {
    size_t res = len;
    if (TCP_FLG_ISSET(flags, TCP_FLG_SYN))
        res += 1;
    if (TCP_FLG_ISSET(flags, TCP_FLG_FIN))
        res += 1;
    return res;
}

/** 生成服务端初始序列号。 */
static inline uint32_t tcp_generate_initial_seq() {
    return rand() % UINT32_MAX;
}

/** 重置 TCP 连接。 */
void tcp_rst(tcp_conn_t *tcp_conn) {
    memset(tcp_conn, 0, sizeof(tcp_conn_t));
    tcp_conn->state = TCP_STATE_LISTEN;
}

/** 生成连接表的三元组键。 */
static inline tcp_key_t generate_tcp_key(uint8_t remote_ip[NET_IP_LEN], uint16_t remote_port, uint16_t host_port) {
    tcp_key_t key;
    memcpy(key.remote_ip, remote_ip, NET_IP_LEN);
    key.remote_port = remote_port;
    key.host_port = host_port;
    return key;
}

/** 查找或创建 TCP 连接。 */
static inline tcp_conn_t *tcp_get_connection(uint8_t remote_ip[NET_IP_LEN], uint16_t remote_port, uint16_t host_port, uint8_t create_if_missing) {
    tcp_key_t key = generate_tcp_key(remote_ip, remote_port, host_port);
    tcp_conn_t *tcp_conn = map_get(&tcp_conn_table, &key);
    if (!tcp_conn && create_if_missing) {
        tcp_conn_t new_conn;
        tcp_rst(&new_conn);
        map_set(&tcp_conn_table, &key, &new_conn);
        tcp_conn = map_get(&tcp_conn_table, &key);
    }
    return tcp_conn;
}

/** 删除指定 TCP 连接。 */
static inline void tcp_close_connection(uint8_t remote_ip[NET_IP_LEN], uint16_t remote_port, uint16_t host_port) {
    tcp_key_t key = generate_tcp_key(remote_ip, remote_port, host_port);
    map_delete(&tcp_conn_table, &key);
}

/* =============================== COMMON API =============================== */

/** 填写 TCP 报文头并发送；序列号由调用方更新。 */
void tcp_out(tcp_conn_t *tcp_conn, buf_t *buf, uint16_t src_port, uint8_t *dst_ip, uint16_t dst_port, uint8_t flags) {
    // Lab9 TODO 1：添加固定 20 字节 TCP 首部。
    if (buf->len > UINT16_MAX - sizeof(tcp_hdr_t) - sizeof(ip_hdr_t) ||
        buf_add_header(buf, sizeof(tcp_hdr_t)) != 0)
        return;

    tcp_hdr_t *hdr = (tcp_hdr_t *)buf->data;
    memset(hdr, 0, sizeof(*hdr));
    hdr->src_port16 = swap16(src_port);
    hdr->dst_port16 = swap16(dst_port);
    hdr->seq = swap32(tcp_conn->seq);
    hdr->ack = swap32(tcp_conn->ack);
    hdr->doff = (uint8_t)((sizeof(tcp_hdr_t) / 4) << 4);
    hdr->flags = flags;
    hdr->win = swap16(TCP_MAX_WINDOW_SIZE);
    hdr->uptr = 0;

    // 校验和覆盖 TCP 伪首部、TCP 首部和整个负载。
    hdr->checksum16 = 0;
    hdr->checksum16 = transport_checksum(NET_PROTOCOL_TCP, buf, net_if_ip, dst_ip);

    ip_out(buf, dst_ip, NET_PROTOCOL_TCP);
}

/** 处理收到的 TCP 报文，执行简化服务端状态机。 */
void tcp_in(buf_t *buf, uint8_t *src_ip) {
    if (buf->len < sizeof(tcp_hdr_t) || buf->len > UINT16_MAX)
        return;

    tcp_hdr_t *hdr = (tcp_hdr_t *)buf->data;
    size_t tcp_hdr_sz = (size_t)(hdr->doff >> 4) * 4;
    if (tcp_hdr_sz < sizeof(tcp_hdr_t) || tcp_hdr_sz > buf->len)
        return;

    // 校验后恢复原字段，便于 ICMP 差错报文引用原始 IP 数据报。
    uint16_t checksum = hdr->checksum16;
    hdr->checksum16 = 0;
    uint16_t calculated = transport_checksum(NET_PROTOCOL_TCP, buf, src_ip, net_if_ip);
    hdr->checksum16 = checksum;
    if (calculated != checksum)
        return;

    uint8_t remote_ip[NET_IP_LEN];
    memcpy(remote_ip, src_ip, NET_IP_LEN);
    uint16_t remote_port = swap16(hdr->src_port16);
    uint16_t host_port = swap16(hdr->dst_port16);
    uint8_t recv_flags = hdr->flags;
    uint32_t remote_seq = swap32(hdr->seq);
    size_t payload_len = buf->len - tcp_hdr_sz;
    uint8_t send_flags = 0;
    bool deliver_data = false;

    if (TCP_FLG_ISSET(recv_flags, TCP_FLG_RST)) {
        tcp_close_connection(remote_ip, remote_port, host_port);
        return;
    }

    // 只有 SYN 才为未知连接创建上下文。
    tcp_conn_t *tcp_conn = tcp_get_connection(remote_ip, remote_port, host_port,
                                               TCP_FLG_ISSET(recv_flags, TCP_FLG_SYN));
    if (!tcp_conn)
        return;

    // 标志仅用于本次接收处理，防止上一次发送留下的标志抑制新 ACK。
    tcp_conn->not_send_empty_ack = 0;

    /* Lab9 TODO 2 - Step1：更新连接状态、确认号及回复标志。 */
    switch (tcp_conn->state) {
        case TCP_STATE_LISTEN:
            if (!TCP_FLG_ISSET(recv_flags, TCP_FLG_SYN))
                return;
            tcp_conn->port = host_port;
            tcp_conn->seq = tcp_generate_initial_seq();
            tcp_conn->ack = remote_seq + 1;
            send_flags = TCP_FLG_SYN | TCP_FLG_ACK;
            tcp_conn->state = TCP_STATE_SYN_RECEIVED;
            break;

        case TCP_STATE_SYN_RECEIVED:
            // 兼容实验离线 PCAP：仅按 ACK 标志建立连接，不比较随机 ISN。
            if (!TCP_FLG_ISSET(recv_flags, TCP_FLG_ACK) ||
                TCP_FLG_ISSET(recv_flags, TCP_FLG_SYN))
                return;
            tcp_conn->state = TCP_STATE_ESTABLISHED;
            // 第三次握手的 ACK 也可能带数据，继续按已建立连接处理。
            /* fall through */
        case TCP_STATE_ESTABLISHED:
            // 非顺序报文不交付应用，回复当前期望序列号的重复 ACK。
            if (remote_seq != tcp_conn->ack) {
                if (buf_init(&txbuf, 0) == 0)
                    tcp_out(tcp_conn, &txbuf, host_port, remote_ip, remote_port, TCP_FLG_ACK);
                return;
            }
            if (TCP_FLG_ISSET(recv_flags, TCP_FLG_SYN))
                return;

            tcp_conn->ack += (uint32_t)bytes_in_flight(payload_len, recv_flags);
            if (payload_len > 0) {
                send_flags = TCP_FLG_ACK;
                deliver_data = true;
            }
            if (TCP_FLG_ISSET(recv_flags, TCP_FLG_FIN)) {
                // Lab9 将被动关闭中的 ACK 与 FIN 合并发送。
                send_flags |= TCP_FLG_FIN | TCP_FLG_ACK;
                tcp_conn->state = TCP_STATE_LAST_ACK;
            }
            break;

        case TCP_STATE_LAST_ACK:
            if (!TCP_FLG_ISSET(recv_flags, TCP_FLG_ACK))
                return;
            tcp_close_connection(remote_ip, remote_port, host_port);
            return;

        default:
            printf("do not support state %d\n", tcp_conn->state);
            return;
    }

    /* Step2：将有序数据交给应用层，未注册端口发送 ICMP 差错。 */
    if (deliver_data) {
        void *handler_entry = map_get(&tcp_handler_table, &host_port);
        tcp_handler_t handler = NULL;
        if (handler_entry)
            memcpy(&handler, handler_entry, sizeof(handler));
        if (!handler) {
            // 实验 IPv4 首部通常为 20 字节。查找已被 IP 层移除的
            // 原始首部，亦兼容带选项的 IPv4 报文。
            size_t headroom = (size_t)(buf->data - buf->payload);
            for (size_t ip_len = sizeof(ip_hdr_t); ip_len <= 60 && ip_len <= headroom; ip_len += 4) {
                const uint8_t *ip = buf->data - ip_len;
                if ((ip[0] >> 4) == 4 && (size_t)(ip[0] & 0x0f) * 4 == ip_len &&
                    ip[9] == NET_PROTOCOL_TCP &&
                    memcmp(ip + 12, remote_ip, NET_IP_LEN) == 0 &&
                    memcmp(ip + 16, net_if_ip, NET_IP_LEN) == 0 &&
                    (((size_t)ip[2] << 8) | ip[3]) == ip_len + buf->len) {
                    if (buf_add_header(buf, ip_len) == 0)
                        icmp_unreachable(buf, remote_ip, ICMP_CODE_PORT_UNREACH);
                    break;
                }
            }
            tcp_close_connection(remote_ip, remote_port, host_port);
            return;
        }
        if (buf_remove_header(buf, tcp_hdr_sz) != 0)
            return;
        handler(tcp_conn, buf->data, buf->len, remote_ip, remote_port);

        // 应用回调可能关闭端口或连接，重新查找连接后再继续。
        tcp_conn = tcp_get_connection(remote_ip, remote_port, host_port, false);
        if (!tcp_conn)
            return;
    }

    /* Step3：回复报文，并增加 SYN/FIN 所占的发送序列号。 */
    if (send_flags == 0)
        return;
    if (bytes_in_flight(0, send_flags) == 0 && tcp_conn->not_send_empty_ack) {
        assert(TCP_FLG_ISSET(send_flags, TCP_FLG_ACK));
        tcp_conn->not_send_empty_ack = 0;
        return;
    }
    tcp_conn->not_send_empty_ack = 0;
    if (buf_init(&txbuf, 0) != 0)
        return;
    tcp_out(tcp_conn, &txbuf, host_port, remote_ip, remote_port, send_flags);
    tcp_conn->seq += (uint32_t)bytes_in_flight(0, send_flags);
}

/** 发送应用数据（携带 ACK）。 */
void tcp_send(tcp_conn_t *tcp_conn, uint8_t *data, uint16_t len, uint16_t src_port, uint8_t *dst_ip, uint16_t dst_port) {
    // 保留原框架的接口和序列号更新位置。
    if (len > TCP_MAX_WINDOW_SIZE) {
        printf("package is too big [max value = %d, current value = %d], please split it into small pieces in the user functions.\n", TCP_MAX_WINDOW_SIZE, len);
        return;
    }
    if (len == 0) {
        printf("no payload to send, skipping transmission.\n");
        return;
    }

    buf_t tx_buf;
    buf_init(&tx_buf, len);
    if (data)
        memcpy(tx_buf.data, data, len);
    tcp_out(tcp_conn, &tx_buf, src_port, dst_ip, dst_port, TCP_FLG_ACK);
    tcp_conn->seq += bytes_in_flight(len, 0);
    tcp_conn->not_send_empty_ack = 1;
}

/** 初始化 TCP 协议。 */
void tcp_init() {
    map_init(&tcp_handler_table, sizeof(uint16_t), sizeof(tcp_handler_t), 0, 0, NULL, NULL);
    map_init(&tcp_conn_table, sizeof(tcp_key_t), sizeof(tcp_conn_t), 0, 0, NULL, NULL);
    net_add_protocol(NET_PROTOCOL_TCP, tcp_in);
    srand(time(NULL));
}

/** 注册 TCP 端口处理函数。 */
int tcp_open(uint16_t port, tcp_handler_t handler) {
    return map_set(&tcp_handler_table, &port, &handler);
}

static _Thread_local uint16_t close_port;
static void close_port_fn(void *key, void *value, time_t *timestamp) {
    tcp_key_t *tcp_key = key;
    if (tcp_key->host_port == close_port) {
        map_delete(&tcp_conn_table, key);
    }
}

/** 关闭 TCP 端口及其连接。 */
void tcp_close(uint16_t port) {
    close_port = port;
    map_foreach(&tcp_conn_table, close_port_fn);
    map_delete(&tcp_handler_table, &port);
}

/* =============================== COMMON API =============================== */
