#include <private/mcfw.h>

#define MIN(a, b) ((a) < (b))? (a) : (b)


void res_default(_Out_ HttpResponse* res, int client_fd) {
    res->minor_version = 1;
    res->response_headers = (struct HttpHeaderArray){0};
    res->code = HTTP_OK;
    res->keep_alive = true;
    res->send_body = true;
    res->range_header = DS_EMPTY();
    res->signature = HTTP_RES_SIGNATURE;
    res->type = CONTENT_NOT_SPECIFIED;
    res->type_string = (DStatic){0};
    sender_default(&res->stream, client_fd);
}


static inline char* get_gmt_date(char* write_at, size_t len) {
    time_t now = time(NULL);
    struct tm *gmt = gmtime(&now);
    // %a = Abbreviated weekday (Sun)
    // %d = Day of month (01)
    // %b = Abbreviated month (Mar)
    // %Y = Year (2026)
    // %H:%M:%S = Time
    strftime(write_at, len, "%a, %d %b %Y %H:%M:%S GMT", gmt);
    return write_at;
}

static void res_consume_headers(HttpResponse* res) {
    // Push essential stuff
    char date_buff[32];

    if (res->stream.total_bytes == 0 && res->code == HTTP_OK) {
        res->code = HTTP_NO_CONTENT;
    }

    DStatic* buff = &res->stream.resp_headers;
    const char* str_status = refl_enum_get_label((REnum*)CACHED_ENUM_STR_STATUS, res->code);
    const char* cont_type_str = (res->type > 0 && res->type < CONTENT_TYPE_N_MEMB)? (char*)MIME_LUT[res->type].full_str : NULL;
    if (cont_type_str == NULL) cont_type_str = MIME_LUT[CONTENT_BINARY].full_str;
    
    DS_WRITE(*buff, 
        "HTTP/1.%d %d %s\r\n"
        "Server: "SERVER_HEADER_VAL"\r\n"
        "Date: %s\r\n"
        "Connection: %s\r\n"
        "Accept-Ranges: None\r\n" // temp
        "Content-Length: %zu\r\n",
        res->minor_version, res->code, 
        str_status + 5, get_gmt_date(date_buff, 32),
        (res->minor_version && res->keep_alive)? "keep-alive" : "close",
        res->stream.total_bytes
    );
    if (res->stream.total_bytes > 0) {
        DS_WRITE(*buff, 
            "Content-Type: %s\r\n", 
            cont_type_str
        );
    }
    if (res->keep_alive == true) {
        DS_WRITE(*buff, 
            "Keep-Alive: timeout=%d, max=%d\r\n",
            (int)(RECV_HEADER_TIMEOUT / 1000), MAX_REQ_PER_CONNECTION 
        );
    }
    DStatic crlf = DS_LIT("\r\n");
    DStatic sep = DS_LIT(": ");

    for (size_t i = 0; i < res->response_headers.count; i++)
    {
        struct HttpOwnedHeader* h = &res->response_headers.data[i];
        DStatic* name = &h->header_name.buff.st;
        DStatic* val = &h->val.buff.st;
        if (!DS_IS_VALID(*name) || !DS_IS_VALID(*val)) continue;
        if (buff->capacity < 
            buff->count + (2 * crlf.count) + 
            sep.count + name->count + 
            val->count
        ) break;
        dstatic_concat(buff, name);
        dstatic_concat(buff, &sep);
        dstatic_concat(buff, val);
        dstatic_concat(buff, &crlf);

        if (h->header_name.is_heap_alloced) DH_FREE(h->header_name.buff.hp);
        if (h->val.is_heap_alloced) DH_FREE(h->val.buff.hp);
    }

    dstatic_concat(buff, &crlf);
    res->stream.total_bytes += buff->count;
}

void res_send(HttpResponse* res, uint64_t timeout_ms) {
    uint8_t __b[MAX_HEADERS_SIZE];
    res->stream.resp_headers = DS_FROM(__b, 0, MAX_HEADERS_SIZE);
    res_consume_headers(res);
    sender_push(&res->stream, timeout_ms, res->send_body);
}

void res_set_req_headers(HttpResponse* res, bool keep_alive, DStatic req_Range){
    res->keep_alive = keep_alive;
    res->range_header = req_Range;
}

void res_allocate_headers(HttpResponse* res, Arena* arena) {
    size_t avail = (arena->alloc_size > arena->used + 16)
        ? (arena->alloc_size - arena->used - 16)
        : 0;
    DStatic b = avail > 0
        ? mcfw_arena_alloc(
            arena,
            MIN(avail, MAX_RES_HEADER_COUNT * sizeof(struct HttpOwnedHeader)),
            true
        )
        : DS_EMPTY();
    res->response_headers = (struct HttpHeaderArray){
        .data = b.s_ptr,
        .count = 0,
        .capacity = DS_IS_VALID(b) ? (b.capacity / sizeof(struct HttpOwnedHeader)) : 0
    };
}

void res_destroy(HttpResponse* res) { 
    res->response_headers = (struct HttpHeaderArray){0};
    res->minor_version = 1;
    res->code = HTTP_OK;
    res->keep_alive = true;
    res->send_body = true;
    res->range_header = DS_EMPTY();
    res->signature = HTTP_RES_SIGNATURE;
    res->type = CONTENT_NOT_SPECIFIED;
    res->type_string = (DStatic){0};
    sender_destroy(&res->stream); 
}

/**
 * @note this is the default state of the content
 */
_Public_ void res_set_content_empty(HttpResponse* res) {
    res->type = CONTENT_NOT_SPECIFIED;
    sender_default(&res->stream, res->stream.client_fd);
}


_Public_ void __res_set_content(HttpResponse* res, HttpContentType t, DBuffer b) {
    res->type = t;
    sender_configure_inm(&res->stream, b, t);
}


/**
 * @brief Serialize an instance and set it as the content of the response.
 * @param res HttpResponse*
 * @param content_type HttpContentType
 * @param reflected_type name of the typedef struct of the reflected type
 * @param instance void* pointer to var 
 */
_Public_ void __res_set_content_serialize__(HttpResponse* res, HttpContentType t, const char* ctype, const void* instance) {
    AppContext* ctx = server_get_ctx();
    // TODO: remove if more types are allowed on the future
    if (t != CONTENT_JSON) {
        mlog_error("Tried to deserialize unsupported type. Only JSON is supported");
        goto _ser_error;
    }
    RStruct* type = refl_fetch_struct_from(ctx->crefl_data->c_handle, ctype);
    if (!type) {
        mlog_error("Couldn't find reflected info about type '%s'", ctype);
        goto _ser_error;
    }
    DHeap buff_serialized = DH_EMPTY();
    buff_serialized.count = json_serialize(type, (void*)instance, &(buff_serialized.h_ptr), true);
    buff_serialized.capacity = buff_serialized.count;

    res->type = t;
    sender_configure_inm(&res->stream, DB_FROM(buff_serialized), t);
    return;
    
_ser_error:
    res_set_status(res, HTTP_INTERNAL_SERVER_ERROR);
    res_set_content_empty(res);
    return;
}

_Public_ void res_set_content_type(HttpResponse* res, DStatic MIME_type_name) {
    // try to find it if or it as a string
    const struct mime_str_map* m = mime_str_lookup(MIME_type_name.s_ptr, MIME_type_name.count);
    if (m) {
        res->type = (HttpContentType)m->id;
        sender_set_mime_flags(&res->stream, res->type);
    }
    res->type_string = MIME_type_name;
    sender_set_mime_flags(&res->stream, CONTENT_OTHER);
}

static inline DStatic get_extension(const DStatic* file_name) {
    uint8_t* ptr = (uint8_t*)memrchr(file_name->s_ptr, '.', file_name->count);
    if (!ptr) return (DStatic){0};
    size_t len = (size_t)file_name->s_ptr - ((size_t)ptr - file_name->count);
    return DS_FROM(ptr, len, len);
}

static inline DStatic get_file_name(const DStatic* file_name) {
    if (!file_name || !file_name->s_ptr || file_name->count == 0) {
        return DS_EMPTY();
    }
    char* ptr = file_name->s_ptr + file_name->count - 1;
    while(ptr != file_name->s_ptr) { 
        if (*ptr == '/') { ptr++; break; }
        ptr--;
    }
    ptrdiff_t d = (ptrdiff_t)ptr - (ptrdiff_t)file_name->s_ptr;
    size_t sz = file_name->count - d;
    return DS_FROM(ptr, sz, sz);
}




/**
 * @brief Send the contents of a file as a response
 * @note HttpContentType will be deduced though file extension. Call ``````
 * @param res HttpResponse*
 * @param downloadable Make the target browser download as a file through the Content-Disposition header
 */
_Public_ void res_set_content_file(
    HttpResponse* res, 
    HttpContentType t,
    DStatic file_path, 
    bool downloadable
) {
    if (!DS_IS_VALID(file_path)) {
        mlog_error("Gotten null ptr as a file path");
        res->code = HTTP_INTERNAL_SERVER_ERROR;
        return;
    }
    if (t == CONTENT_NOT_SPECIFIED) {
        DStatic extension = get_extension(&file_path);
        const struct mime_ext_map* m = mime_ext_lookup(extension.s_ptr, extension.count);
        if (m) {
            t = m->id;
        }
    }
    res->type = t;
    if (!sender_configure_file(&res->stream, file_path, t, res->range_header)) {
        res_destroy(res);
        res_default(res, res->stream.client_fd);
        res->code = HTTP_NOT_FOUND;
        // res->keep_alive = false;
        return;
    }

    if (downloadable) {
        DStatic fn = get_file_name(&file_path);
        DHeap dh = DH_NEW(fn.count + 32);
        if (DH_IS_VALID(dh)) {
            DH_WRITE(dh, "attachment; filename=\"%.*s\"", DS_ARGS(fn));
            bool added = res_add_header(res, DS_LIT("Content-Disposition"), dh);
            if (!added) {
                DH_FREE(dh);
            }
        }
    }
}

/**
 * @brief Set HTTP status code that will be sent to the client.
 * @note HTTP_OK (200) is the default code, if this code is desired
 * you can omit calling this function
 */
_Public_ void res_set_status(HttpResponse* res, HttpStatusCode code) {
    res->code = code;
}

/**
 * @brief Add a header to the HTTP response.
 * @returns true if headers was successfully added. 
 * There is a limit of 128 headers, after which, false is returned
 */
_Public_ bool __res_add_header(HttpResponse* res, DBuffer name, DBuffer value) {
    if (res->response_headers.count >= res->response_headers.capacity) {
        return false;
    }
    res->response_headers.data[res->response_headers.count++] = 
        (struct HttpOwnedHeader){
            .header_name = name,
            .val = value
        };
    return true;
}

_Public_ void res_close_connection(HttpResponse* res) {
    res->keep_alive = false;
}

// Cookies.h impls

_Public_ bool cookie_set(HttpResponse* res, DStatic name, DStatic value, CookieSettings cs) {
    // Allocate buffer
    // It is in the heap because i want to leave the stack to user app as much as possible.
    DHeap b = DH_NEW(
        name.count + value.count + cs.path.count + cs.domain.count + 256
    );
    DH_WRITE(b, "%.*s=%.*s; SameSite=%s",
        DS_ARGS(name), DS_ARGS(value), 
        cs.same_site_strict? "Strict" : "Lax"
    );
    if (cs.max_age > 0) {
        DH_WRITE(b, "; Max-Age=%lu", cs.max_age);
    }
    if (cs.http_only) {
        DStatic ho = DS_LIT("; HttpOnly");
        dheap_concat(&b, &ho);
    }
    if (cs.secure) {
        DStatic ho = DS_LIT("; Secure");
        dheap_concat(&b, &ho);
    }
    if (DS_IS_VALID(cs.path) && cs.path.count > 0) {
        DH_WRITE(b, "; Path=%.*s", DS_ARGS(cs.path));
    }
    if (DS_IS_VALID(cs.domain) && cs.domain.count > 0) {
        DH_WRITE(b, "; Domain=%.*s", DS_ARGS(cs.domain));
    }
    return res_add_header(res, DS_LIT("Set-Cookie"), b);
}