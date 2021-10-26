#include "util.h"
#include "utilc.h"
#include "uvm.h"
#include "photo.h"
#include "uv.h"

using namespace util;

//定义全局变量
uvm_t        *g_uvm;

static void on_http_request_write(uvm_http_request_t *req, int status) {
    uvm_http_request_close(req);
}

static void on_http_server_request(uvm_http_t *server, uvm_http_request_t *req, uvm_http_request_data_t *request) {
    if(req->data == NULL) {
        //当前请求的第一次回调
    }

    if(request->complete) {
        log_debug("root", "%s %s", request->method, request->path);
        uvm_http_request_set_status(req, 200, NULL);
        uvm_http_request_set_header(req, "header1", "hahahaha");
        uvm_http_request_set_write_cb(req, on_http_request_write);
        uvm_http_request_write_end(req, "http server test", 16);
    }
}

/**
 * 扫描源文件目录
 */
static uv_timer_t event_timer;
static void OnEventTimer(uv_timer_t* handle) {
    log_debug("root", "scan timer start");
    g_photo.ScanDir();
}

int main(int argc, char* argv[]) {
    uv_loop_t *uv = uv_default_loop();

    /** 创建日志文件 */
    uvm_log_filter_t filter[] = {{uvm_log_level_debug, uvm_log_filter_match_accept, uvm_log_filter_match_deny},{uvm_log_level_none}};
    uvm_log_appender_consol_t appdc[] = {
        {"consol", filter, uvm_log_consol_target_system_out },
        {NULL}
    };
    uvm_log_appender_rolling_file_t appdr[] = {
        {"rolling1", filter, ".\\log\\linas\\log.txt", 1, "", 0, 0, 1024*10240, 10},
        {NULL}
    };
    uvm_log_logger_t logger[] = {
        {"root", uvm_log_level_debug, "consol,rolling1", 0},
        {"tcp", uvm_log_level_info, "consol,rolling1", 0},
        {"http", uvm_log_level_info, "consol,rolling1", 0},
        {NULL}
    };
    uvm_log_config_t conf = {appdc, NULL, appdr, logger, 1};
    g_uvm = uvm_init(uv);
    uvm_log_crate(g_uvm, &conf, &global_log);
    log_debug("root", "version: %s %s", __DATE__, __TIME__);

    /** 加载配置文件 */
    if (!Settings::loadFromProfile(".\\linas.conf")) {
        log_error("root", "Settings file error");
        return -1;
    }
    log_debug("root", "Settings::loadFromProfile ok");
    g_photo.Init();

    //http服务
    uvm_http_server_conf_t http_conf = {"0.0.0.0", 8953, 20, 512, on_http_server_request};
    uvm_http_t *http_server;
    uvm_http_server_crate(g_uvm, &http_conf, &http_server);
    
    //定时扫描文件夹
    uv_timer_init(uv, &event_timer);
    uv_timer_start(&event_timer, OnEventTimer, 1, 60000);
    uv_run(uv, UV_RUN_DEFAULT);

    util_sleep2(INFINITE);

    return 0;
}