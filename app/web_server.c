#include "driver.h"
#include "net.h"
#include "tcp.h"

#define HTTP_MAX_PATH_LENGTH 1024
#define HTTP_MAX_RESPONSE_LENGTH 1024
#define HTTP_LISTEN_PORT 80

/**
 * @brief 根据文件路径返回对应的 MIME 类型
 * @param file_path 文件路径
 * @return MIME 类型字符串
 */
static inline const char *http_get_mime_type(const char *file_path) {
    if (strstr(file_path, ".html") || strstr(file_path, ".htm")) {
        return "text/html; charset=utf-8";
    } else if (strstr(file_path, ".css")) {
        return "text/css";
    } else if (strstr(file_path, ".jpg") || strstr(file_path, ".jpeg")) {
        return "image/jpeg";
    }
    return "application/octet-stream";  // 默认类型
}

/**
 * @brief 响应函数
 * @param tcp_conn  指向当前 TCP 连接的指针
 * @param url_path  资源文件路径
 * @param port      本连接端口
 * @param dst_ip    目标 IP 地址
 * @param dst_port  目标端口
 */
void http_respond(tcp_conn_t *tcp_conn, char *url_path, uint16_t port, uint8_t *dst_ip, uint16_t dst_port) {
    FILE *file = NULL;
    char file_path[HTTP_MAX_PATH_LENGTH];
    char resp_buffer[HTTP_MAX_RESPONSE_LENGTH] = {0};
    size_t content_length = 0;

    // 根路径默认返回 index.html；限制路径长度并拒绝上级目录访问。
    if (url_path && url_path[0] == '/' && !strstr(url_path, "..") && !strchr(url_path, '\\')) {
        const char *resource = strcmp(url_path, "/") == 0 ? "/index.html" : url_path;
        int n = snprintf(file_path, sizeof(file_path), "%s%s", HTTP_RESOURCE_DIR, resource);
        if (n >= 0 && (size_t)n < sizeof(file_path))
            file = fopen(file_path, "rb");
    }

    // 在发送响应之前获取文件字节数；文件读取失败也按 404 处理。
    if (file) {
        long length = -1;
        if (fseek(file, 0, SEEK_END) == 0)
            length = ftell(file);
        if (length < 0 || fseek(file, 0, SEEK_SET) != 0) {
            fclose(file);
            file = NULL;
        } else {
            content_length = (size_t)length;
        }
    }

    if (!file) {
        char *not_found_body = "<HTML><TITLE>Not Found</TITLE>\r\n"
                               "The resource specified\r\n"
                               "is unavailable or nonexistent.\r\n"
                               "</BODY></HTML>\r\n";

        /* Step1：发送 HTTP 404 响应头及响应体。 */
        sprintf(resp_buffer, "HTTP/1.1 404 NOT FOUND\r\n");
        tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

        sprintf(resp_buffer, "Connection: Keep-Alive\r\n");
        tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

        sprintf(resp_buffer, "Content-Type: text/html; charset=utf-8\r\n");
        tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

        sprintf(resp_buffer, "Content-Length: %zu\r\n", strlen(not_found_body));
        tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

        // 空行分隔响应头和响应体。
        sprintf(resp_buffer, "\r\n");
        tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);
        tcp_send(tcp_conn, (uint8_t *)not_found_body, strlen(not_found_body), port, dst_ip, dst_port);
        return;
    }

    /* Step2：发送 HTTP 200 响应头。 */
    sprintf(resp_buffer, "HTTP/1.1 200 OK\r\n");
    tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

    sprintf(resp_buffer, "Connection: Keep-Alive\r\n");
    tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

    const char *content_type = http_get_mime_type(file_path);
    sprintf(resp_buffer, "Content-Type: %s\r\n", content_type);
    tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

    sprintf(resp_buffer, "Content-Length: %zu\r\n", content_length);
    tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

    sprintf(resp_buffer, "\r\n");
    tcp_send(tcp_conn, (uint8_t *)resp_buffer, strlen(resp_buffer), port, dst_ip, dst_port);

    /* Step3：按实际读取的字节数分块发送响应体（支持二进制图片）。 */
    size_t bytes_read;
    while ((bytes_read = fread(resp_buffer, 1, sizeof(resp_buffer), file)) > 0) {
        tcp_send(tcp_conn, (uint8_t *)resp_buffer, (uint16_t)bytes_read, port, dst_ip, dst_port);
    }

    fclose(file);
}

void http_request_handler(tcp_conn_t *tcp_conn, uint8_t *data, size_t len, uint8_t *src_ip, uint16_t src_port) {
    char method[4];
    char url_path[HTTP_MAX_PATH_LENGTH];

    // 提取 HTTP 方法。目前仅支持 "GET" 请求
    // 仅在本次数据范围内解析，避免读取未终止或不完整的请求。
    if (len < 4 || memcmp(data, "GET ", 4) != 0)
        return;
    memcpy(method, data, 3);
    method[3] = '\0';
    if (strcmp(method, "GET") != 0)
        return;

    // 获取请求 URL
    size_t idx = 4;
    size_t j = 0;
    while (idx < len && data[idx] != ' ') {
        if (j >= sizeof(url_path) - 1 || data[idx] == '\0' || data[idx] == '\r' || data[idx] == '\n')
            return;
        url_path[j++] = (char)data[idx++];
    }
    if (idx == len || j == 0)
        return;
    url_path[j] = '\0';

    // 发送响应
    http_respond(tcp_conn, url_path, HTTP_LISTEN_PORT, src_ip, src_port);
}

int main(int argc, char const *argv[]) {
    if (net_init() == -1) {  // 初始化协议栈
        printf("net init failed.");
        return -1;
    }

    tcp_open(HTTP_LISTEN_PORT, http_request_handler);  // 注册端口的tcp监听回调

    while (1) {
        net_poll();  // 一次主循环
    }

    return 0;
}
