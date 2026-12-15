#include "cloud_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include <jni.h>

static void jni_describe_exception(JNIEnv *env, char *out, size_t cap) {
    if (!(*env)->ExceptionCheck(env)) return;
    jthrowable ex = (*env)->ExceptionOccurred(env);
    (*env)->ExceptionClear(env);
    if (!ex) {
        snprintf(out, cap, "Unknown Java exception");
        return;
    }
    jclass cls = (*env)->GetObjectClass(env, ex);
    jmethodID mid = cls ? (*env)->GetMethodID(env, cls, "toString", "()Ljava/lang/String;") : NULL;
    jstring jmsg = mid ? (jstring)(*env)->CallObjectMethod(env, ex, mid) : NULL;
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        jmsg = NULL;
    }
    if (jmsg) {
        const char *utf = (*env)->GetStringUTFChars(env, jmsg, NULL);
        if (utf) {
            snprintf(out, cap, "%s", utf);
            (*env)->ReleaseStringUTFChars(env, jmsg, utf);
        }
        (*env)->DeleteLocalRef(env, jmsg);
    } else {
        snprintf(out, cap, "Java HTTP exception");
    }
    if (cls) (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, ex);
}

bool cloud_http_request(const char *method,
                        const char *url,
                        const CloudHttpHeader *headers,
                        size_t num_headers,
                        const uint8_t *req_body,
                        size_t req_body_len,
                        int connect_timeout_ms,
                        int read_timeout_ms,
                        size_t max_resp_bytes,
                        CloudHttpResponse *out_resp) {
    memset(out_resp, 0, sizeof *out_resp);
    if (!method || !url) {
        snprintf(out_resp->error, sizeof out_resp->error, "Invalid HTTP arguments");
        return false;
    }
    if (connect_timeout_ms <= 0) connect_timeout_ms = 10000;
    if (read_timeout_ms <= 0) read_timeout_ms = 20000;
    if (max_resp_bytes == 0) max_resp_bytes = 16u << 20;

    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env) {
        snprintf(out_resp->error, sizeof out_resp->error, "JNIEnv unavailable");
        return false;
    }
    if ((*env)->PushLocalFrame(env, 64) != 0) {
        snprintf(out_resp->error, sizeof out_resp->error, "JNI PushLocalFrame failed");
        return false;
    }

    bool ok = false;
    jobject conn = NULL;

    jclass cls_url = (*env)->FindClass(env, "java/net/URL");
    jclass cls_conn = (*env)->FindClass(env, "java/net/HttpURLConnection");
    jclass cls_os = (*env)->FindClass(env, "java/io/OutputStream");
    jclass cls_is = (*env)->FindClass(env, "java/io/InputStream");
    if (!cls_url || !cls_conn || !cls_os || !cls_is) {
        jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
        if (!out_resp->error[0]) snprintf(out_resp->error, sizeof out_resp->error, "Missing Java net/io classes");
        goto cleanup;
    }

    jmethodID mid_url_init = (*env)->GetMethodID(env, cls_url, "<init>", "(Ljava/lang/String;)V");
    jmethodID mid_open = (*env)->GetMethodID(env, cls_url, "openConnection", "()Ljava/net/URLConnection;");
    jmethodID mid_redir = (*env)->GetMethodID(env, cls_conn, "setInstanceFollowRedirects", "(Z)V");
    jmethodID mid_method = (*env)->GetMethodID(env, cls_conn, "setRequestMethod", "(Ljava/lang/String;)V");
    jmethodID mid_ct = (*env)->GetMethodID(env, cls_conn, "setConnectTimeout", "(I)V");
    jmethodID mid_rt = (*env)->GetMethodID(env, cls_conn, "setReadTimeout", "(I)V");
    jmethodID mid_caches = (*env)->GetMethodID(env, cls_conn, "setUseCaches", "(Z)V");
    jmethodID mid_prop = (*env)->GetMethodID(env, cls_conn, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V");
    jmethodID mid_do_out = (*env)->GetMethodID(env, cls_conn, "setDoOutput", "(Z)V");
    jmethodID mid_fixed = (*env)->GetMethodID(env, cls_conn, "setFixedLengthStreamingMode", "(I)V");
    jmethodID mid_get_os = (*env)->GetMethodID(env, cls_conn, "getOutputStream", "()Ljava/io/OutputStream;");
    jmethodID mid_code = (*env)->GetMethodID(env, cls_conn, "getResponseCode", "()I");
    jmethodID mid_hdr = (*env)->GetMethodID(env, cls_conn, "getHeaderField", "(Ljava/lang/String;)Ljava/lang/String;");
    jmethodID mid_get_is = (*env)->GetMethodID(env, cls_conn, "getInputStream", "()Ljava/io/InputStream;");
    jmethodID mid_get_es = (*env)->GetMethodID(env, cls_conn, "getErrorStream", "()Ljava/io/InputStream;");
    jmethodID mid_disc = (*env)->GetMethodID(env, cls_conn, "disconnect", "()V");
    jmethodID mid_os_write = (*env)->GetMethodID(env, cls_os, "write", "([BII)V");
    jmethodID mid_os_flush = (*env)->GetMethodID(env, cls_os, "flush", "()V");
    jmethodID mid_os_close = (*env)->GetMethodID(env, cls_os, "close", "()V");
    jmethodID mid_is_read = (*env)->GetMethodID(env, cls_is, "read", "([BII)I");
    jmethodID mid_is_close = (*env)->GetMethodID(env, cls_is, "close", "()V");

    if ((*env)->ExceptionCheck(env)) {
        jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
        goto cleanup;
    }

    jstring j_url = (*env)->NewStringUTF(env, url);
    jobject url_obj = (*env)->NewObject(env, cls_url, mid_url_init, j_url);
    if ((*env)->ExceptionCheck(env) || !url_obj) {
        jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
        goto cleanup;
    }

    conn = (*env)->CallObjectMethod(env, url_obj, mid_open);
    if ((*env)->ExceptionCheck(env) || !conn) {
        jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
        goto cleanup;
    }
    if (!(*env)->IsInstanceOf(env, conn, cls_conn)) {
        snprintf(out_resp->error, sizeof out_resp->error, "URLConnection is not HttpURLConnection");
        goto cleanup;
    }

    (*env)->CallVoidMethod(env, conn, mid_redir, JNI_TRUE);
    (*env)->CallVoidMethod(env, conn, mid_ct, (jint)connect_timeout_ms);
    (*env)->CallVoidMethod(env, conn, mid_rt, (jint)read_timeout_ms);
    (*env)->CallVoidMethod(env, conn, mid_caches, JNI_FALSE);

    jstring j_method = (*env)->NewStringUTF(env, method);
    (*env)->CallVoidMethod(env, conn, mid_method, j_method);
    if ((*env)->ExceptionCheck(env)) {
        jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
        goto cleanup;
    }

    bool has_ua = false;
    for (size_t i = 0; i < num_headers; ++i) {
        if (!headers[i].name || !headers[i].value) continue;
        if (strcasecmp(headers[i].name, "User-Agent") == 0) has_ua = true;
        jstring jn = (*env)->NewStringUTF(env, headers[i].name);
        jstring jv = (*env)->NewStringUTF(env, headers[i].value);
        (*env)->CallVoidMethod(env, conn, mid_prop, jn, jv);
        (*env)->DeleteLocalRef(env, jn);
        (*env)->DeleteLocalRef(env, jv);
    }
    if (!has_ua) {
        jstring jn = (*env)->NewStringUTF(env, "User-Agent");
        jstring jv = (*env)->NewStringUTF(env, "BOTWRecompAndroid/1.0");
        (*env)->CallVoidMethod(env, conn, mid_prop, jn, jv);
        (*env)->DeleteLocalRef(env, jn);
        (*env)->DeleteLocalRef(env, jv);
    }

    if (req_body && req_body_len > 0) {
        (*env)->CallVoidMethod(env, conn, mid_do_out, JNI_TRUE);
        (*env)->CallVoidMethod(env, conn, mid_fixed, (jint)req_body_len);
        jobject os = (*env)->CallObjectMethod(env, conn, mid_get_os);
        if ((*env)->ExceptionCheck(env) || !os) {
            jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
            goto cleanup;
        }
        const size_t chunk_cap = 65536;
        jbyteArray jbuf = (*env)->NewByteArray(env, (jsize)(req_body_len < chunk_cap ? req_body_len : chunk_cap));
        size_t off = 0;
        while (off < req_body_len) {
            size_t chunk = req_body_len - off;
            if (chunk > chunk_cap) chunk = chunk_cap;
            (*env)->SetByteArrayRegion(env, jbuf, 0, (jsize)chunk, (const jbyte *)(req_body + off));
            (*env)->CallVoidMethod(env, os, mid_os_write, jbuf, 0, (jint)chunk);
            if ((*env)->ExceptionCheck(env)) {
                jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
                (*env)->CallVoidMethod(env, os, mid_os_close);
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                goto cleanup;
            }
            off += chunk;
        }
        (*env)->CallVoidMethod(env, os, mid_os_flush);
        (*env)->CallVoidMethod(env, os, mid_os_close);
        if ((*env)->ExceptionCheck(env)) {
            jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
            goto cleanup;
        }
        (*env)->DeleteLocalRef(env, jbuf);
        (*env)->DeleteLocalRef(env, os);
    }

    jint status = (*env)->CallIntMethod(env, conn, mid_code);
    if ((*env)->ExceptionCheck(env)) {
        jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
        goto cleanup;
    }
    out_resp->status_code = (int)status;

    {
        jstring j_ra_k = (*env)->NewStringUTF(env, "Retry-After");
        jstring j_ra_v = (jstring)(*env)->CallObjectMethod(env, conn, mid_hdr, j_ra_k);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (j_ra_v) {
            const char *utf = (*env)->GetStringUTFChars(env, j_ra_v, NULL);
            if (utf) {
                snprintf(out_resp->retry_after, sizeof out_resp->retry_after, "%s", utf);
                (*env)->ReleaseStringUTFChars(env, j_ra_v, utf);
            }
            (*env)->DeleteLocalRef(env, j_ra_v);
        }
        (*env)->DeleteLocalRef(env, j_ra_k);
    }

    jobject is = NULL;
    if (status >= 200 && status < 400) {
        is = (*env)->CallObjectMethod(env, conn, mid_get_is);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            is = NULL;
        }
    }
    if (!is) {
        is = (*env)->CallObjectMethod(env, conn, mid_get_es);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            is = NULL;
        }
    }

    size_t cap = 4096;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        snprintf(out_resp->error, sizeof out_resp->error, "Out of memory");
        goto cleanup;
    }
    buf[0] = '\0';

    if (is) {
        const size_t rchunk = 65536;
        jbyteArray jrbuf = (*env)->NewByteArray(env, (jsize)rchunk);
        for (;;) {
            jint n = (*env)->CallIntMethod(env, is, mid_is_read, jrbuf, 0, (jint)rchunk);
            if ((*env)->ExceptionCheck(env)) {
                jni_describe_exception(env, out_resp->error, sizeof out_resp->error);
                free(buf);
                buf = NULL;
                (*env)->CallVoidMethod(env, is, mid_is_close);
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                goto cleanup;
            }
            if (n <= 0) break;
            if (len + (size_t)n > max_resp_bytes) {
                snprintf(out_resp->error, sizeof out_resp->error, "Response exceeded %zu bytes", max_resp_bytes);
                free(buf);
                buf = NULL;
                (*env)->CallVoidMethod(env, is, mid_is_close);
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                goto cleanup;
            }
            if (len + (size_t)n + 1 > cap) {
                size_t ncap = cap * 2;
                while (ncap < len + (size_t)n + 1) ncap *= 2;
                uint8_t *nb = (uint8_t *)realloc(buf, ncap);
                if (!nb) {
                    free(buf);
                    buf = NULL;
                    snprintf(out_resp->error, sizeof out_resp->error, "Out of memory");
                    goto cleanup;
                }
                buf = nb;
                cap = ncap;
            }
            (*env)->GetByteArrayRegion(env, jrbuf, 0, n, (jbyte *)(buf + len));
            len += (size_t)n;
        }
        buf[len] = '\0';
        (*env)->CallVoidMethod(env, is, mid_is_close);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }

    out_resp->body = buf;
    out_resp->body_len = len;
    ok = true;

cleanup:
    if (conn && mid_disc) {
        (*env)->CallVoidMethod(env, conn, mid_disc);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    (*env)->PopLocalFrame(env, NULL);
    return ok;
}

#else

bool cloud_http_request(const char *method,
                        const char *url,
                        const CloudHttpHeader *headers,
                        size_t num_headers,
                        const uint8_t *req_body,
                        size_t req_body_len,
                        int connect_timeout_ms,
                        int read_timeout_ms,
                        size_t max_resp_bytes,
                        CloudHttpResponse *out_resp) {
    (void)method; (void)url; (void)headers; (void)num_headers;
    (void)req_body; (void)req_body_len; (void)connect_timeout_ms;
    (void)read_timeout_ms; (void)max_resp_bytes;
    memset(out_resp, 0, sizeof *out_resp);
    snprintf(out_resp->error, sizeof out_resp->error, "HTTPS transport only implemented for Android JNI");
    return false;
}

#endif

void cloud_http_free(CloudHttpResponse *resp) {
    if (!resp) return;
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
}
