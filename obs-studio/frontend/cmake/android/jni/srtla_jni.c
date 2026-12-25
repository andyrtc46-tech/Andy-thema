/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Lightweight native SRTLA / multi-link UDP relay JNI bridge for Android.
 *
 * Implements the native methods declared in com.obsproject.studio.ObsSrtlaHost:
 *   - nativeStart(String remoteHost, int remotePort, int localPort)
 *   - nativeStop()
 *   - nativeOnNetworkAvailable(long networkHandle, String label)
 *   - nativeOnNetworkLost(long networkHandle)
 *
 * Listens on 127.0.0.1:<localPort> for UDP packets from OBS's SRT output and
 * forwards them across up to SRTLA_MAX_LINKS upstream sockets bound to active
 * Android networks via ObsSrtlaHost.bindFdToNetwork(fd, networkHandle).
 */

#include <arpa/inet.h>
#include <errno.h>
#include <jni.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "OBS-srtla-jni", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "OBS-srtla-jni", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "OBS-srtla-jni", __VA_ARGS__)
#else
#define LOGI(...) do { printf(__VA_ARGS__); printf("\n"); } while (0)
#define LOGW(...) do { printf(__VA_ARGS__); printf("\n"); } while (0)
#define LOGE(...) do { fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while (0)
#endif

#define SRTLA_MAX_LINKS 8
#define SRTLA_BUF_SIZE  2048

typedef struct {
    int fd;
    jlong network_handle;
    char label[32];
    bool active;
} srtla_link_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static bool g_running = false;
static bool g_thread_started = false;

static JavaVM *g_jvm = NULL;
static jclass g_host_class = NULL;
static jmethodID g_bind_fd_method = NULL;

static int g_local_fd = -1;
static struct sockaddr_storage g_remote_addr;
static socklen_t g_remote_addr_len = 0;
static struct sockaddr_storage g_client_addr;
static socklen_t g_client_addr_len = 0;
static bool g_has_client = false;

static srtla_link_t g_links[SRTLA_MAX_LINKS];
static int g_next_link_idx = 0;

static void close_link_locked(srtla_link_t *link)
{
    if (link->fd >= 0) {
        close(link->fd);
        link->fd = -1;
    }
    link->active = false;
    link->network_handle = 0;
    link->label[0] = '\0';
}

static bool bind_fd_via_jni(int fd, jlong network_handle)
{
    if (!g_jvm || !g_host_class || !g_bind_fd_method || fd < 0)
        return false;

    JNIEnv *env = NULL;
    bool attached = false;
    jint res = (*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) != JNI_OK)
            return false;
        attached = true;
    } else if (res != JNI_OK) {
        return false;
    }

    jboolean ok = (*env)->CallStaticBooleanMethod(
        env, g_host_class, g_bind_fd_method, (jint)fd, network_handle);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        ok = JNI_FALSE;
    }

    if (attached)
        (*g_jvm)->DetachCurrentThread(g_jvm);

    return ok == JNI_TRUE;
}

static int create_upstream_socket(int family, jlong network_handle)
{
    int fd = socket(family, SOCK_DGRAM, 0);
    if (fd < 0) {
        LOGW("socket() failed: %s", strerror(errno));
        return -1;
    }
    if (network_handle != 0 && !bind_fd_via_jni(fd, network_handle)) {
        LOGW("bindFdToNetwork failed for handle=%lld; using default route",
             (long long)network_handle);
    }
    return fd;
}

static void *relay_thread_main(void *arg)
{
    (void)arg;
    uint8_t buf[SRTLA_BUF_SIZE];
    LOGI("SRTLA relay thread started");

    while (true) {
        struct pollfd fds[1 + SRTLA_MAX_LINKS];
        int map_link_idx[1 + SRTLA_MAX_LINKS];
        nfds_t nfds = 0;

        pthread_mutex_lock(&g_lock);
        bool running = g_running;
        int local_fd = g_local_fd;
        if (!running || local_fd < 0) {
            pthread_mutex_unlock(&g_lock);
            break;
        }

        fds[nfds].fd = local_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        map_link_idx[nfds] = -1;
        nfds++;

        for (int i = 0; i < SRTLA_MAX_LINKS; i++) {
            if (g_links[i].active && g_links[i].fd >= 0) {
                fds[nfds].fd = g_links[i].fd;
                fds[nfds].events = POLLIN;
                fds[nfds].revents = 0;
                map_link_idx[nfds] = i;
                nfds++;
            }
        }
        pthread_mutex_unlock(&g_lock);

        int pr = poll(fds, nfds, 100);
        if (pr <= 0)
            continue;

        for (nfds_t i = 0; i < nfds; i++) {
            if (!(fds[i].revents & POLLIN))
                continue;

            if (map_link_idx[i] == -1) {
                /* Packet from local OBS SRT output -> send over next active upstream link */
                struct sockaddr_storage src;
                socklen_t src_len = sizeof(src);
                ssize_t n = recvfrom(fds[i].fd, buf, sizeof(buf), 0,
                                     (struct sockaddr *)&src, &src_len);
                if (n <= 0)
                    continue;

                pthread_mutex_lock(&g_lock);
                memcpy(&g_client_addr, &src, src_len);
                g_client_addr_len = src_len;
                g_has_client = true;

                int send_fd = -1;
                for (int tries = 0; tries < SRTLA_MAX_LINKS; tries++) {
                    int idx = (g_next_link_idx + tries) % SRTLA_MAX_LINKS;
                    if (g_links[idx].active && g_links[idx].fd >= 0) {
                        send_fd = g_links[idx].fd;
                        g_next_link_idx = (idx + 1) % SRTLA_MAX_LINKS;
                        break;
                    }
                }
                if (send_fd >= 0 && g_remote_addr_len > 0) {
                    sendto(send_fd, buf, (size_t)n, 0,
                           (const struct sockaddr *)&g_remote_addr,
                           g_remote_addr_len);
                }
                pthread_mutex_unlock(&g_lock);
            } else {
                /* Return packet from remote server -> send back to local OBS SRT output */
                ssize_t n = recvfrom(fds[i].fd, buf, sizeof(buf), 0, NULL, NULL);
                if (n <= 0)
                    continue;

                pthread_mutex_lock(&g_lock);
                if (g_local_fd >= 0 && g_has_client) {
                    sendto(g_local_fd, buf, (size_t)n, 0,
                           (const struct sockaddr *)&g_client_addr,
                           g_client_addr_len);
                }
                pthread_mutex_unlock(&g_lock);
            }
        }
    }

    LOGI("SRTLA relay thread stopped");
    return NULL;
}

static bool resolve_remote(const char *host, int port)
{
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_family = AF_UNSPEC;

    struct addrinfo *res = NULL;
    int err = getaddrinfo(host, port_str, &hints, &res);
    if (err != 0 || !res) {
        LOGE("getaddrinfo(%s:%d) failed: %s", host, port, gai_strerror(err));
        return false;
    }

    memcpy(&g_remote_addr, res->ai_addr, res->ai_addrlen);
    g_remote_addr_len = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return true;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    (void)reserved;
    g_jvm = vm;

    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK)
        return JNI_ERR;

    jclass local_cls = (*env)->FindClass(env, "com/obsproject/studio/ObsSrtlaHost");
    if (local_cls) {
        g_host_class = (jclass)(*env)->NewGlobalRef(env, local_cls);
        g_bind_fd_method = (*env)->GetStaticMethodID(
            env, g_host_class, "bindFdToNetwork", "(IJ)Z");
        (*env)->DeleteLocalRef(env, local_cls);
    }

    for (int i = 0; i < SRTLA_MAX_LINKS; i++) {
        g_links[i].fd = -1;
        g_links[i].active = false;
    }

    LOGI("libsrtla JNI loaded");
    return JNI_VERSION_1_6;
}

JNIEXPORT jboolean JNICALL
Java_com_obsproject_studio_ObsSrtlaHost_nativeStart(
    JNIEnv *env, jclass clazz, jstring remoteHost, jint remotePort, jint localPort)
{
    (void)clazz;
    if (!remoteHost || remotePort <= 0 || localPort <= 0)
        return JNI_FALSE;

    const char *host = (*env)->GetStringUTFChars(env, remoteHost, NULL);
    if (!host)
        return JNI_FALSE;

    pthread_mutex_lock(&g_lock);
    if (g_running) {
        pthread_mutex_unlock(&g_lock);
        (*env)->ReleaseStringUTFChars(env, remoteHost, host);
        return JNI_TRUE;
    }

    if (!resolve_remote(host, (int)remotePort)) {
        pthread_mutex_unlock(&g_lock);
        (*env)->ReleaseStringUTFChars(env, remoteHost, host);
        return JNI_FALSE;
    }

    int lfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (lfd < 0) {
        LOGE("local socket() failed: %s", strerror(errno));
        pthread_mutex_unlock(&g_lock);
        (*env)->ReleaseStringUTFChars(env, remoteHost, host);
        return JNI_FALSE;
    }

    int reuse = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in laddr;
    memset(&laddr, 0, sizeof(laddr));
    laddr.sin_family = AF_INET;
    laddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    laddr.sin_port = htons((uint16_t)localPort);

    if (bind(lfd, (struct sockaddr *)&laddr, sizeof(laddr)) < 0) {
        LOGE("bind(127.0.0.1:%d) failed: %s", (int)localPort, strerror(errno));
        close(lfd);
        pthread_mutex_unlock(&g_lock);
        (*env)->ReleaseStringUTFChars(env, remoteHost, host);
        return JNI_FALSE;
    }

    g_local_fd = lfd;
    g_has_client = false;
    g_running = true;

    /* Ensure at least one fallback upstream socket exists on default route */
    int has_active = 0;
    for (int i = 0; i < SRTLA_MAX_LINKS; i++) {
        if (g_links[i].active) {
            has_active = 1;
            break;
        }
    }
    if (!has_active) {
        int ufd = create_upstream_socket(g_remote_addr.ss_family, 0);
        if (ufd >= 0) {
            g_links[0].fd = ufd;
            g_links[0].network_handle = 0;
            snprintf(g_links[0].label, sizeof(g_links[0].label), "default");
            g_links[0].active = true;
        }
    }

    if (pthread_create(&g_thread, NULL, relay_thread_main, NULL) != 0) {
        LOGE("pthread_create() failed");
        g_running = false;
        close(g_local_fd);
        g_local_fd = -1;
        pthread_mutex_unlock(&g_lock);
        (*env)->ReleaseStringUTFChars(env, remoteHost, host);
        return JNI_FALSE;
    }
    g_thread_started = true;

    LOGI("SRTLA native proxy started: 127.0.0.1:%d -> %s:%d",
         (int)localPort, host, (int)remotePort);
    pthread_mutex_unlock(&g_lock);
    (*env)->ReleaseStringUTFChars(env, remoteHost, host);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_obsproject_studio_ObsSrtlaHost_nativeStop(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_lock);
    bool was_started = g_thread_started;
    g_running = false;
    g_thread_started = false;
    if (g_local_fd >= 0) {
        close(g_local_fd);
        g_local_fd = -1;
    }
    for (int i = 0; i < SRTLA_MAX_LINKS; i++)
        close_link_locked(&g_links[i]);
    g_has_client = false;
    g_remote_addr_len = 0;
    pthread_mutex_unlock(&g_lock);

    if (was_started)
        pthread_join(g_thread, NULL);
}

JNIEXPORT void JNICALL
Java_com_obsproject_studio_ObsSrtlaHost_nativeOnNetworkAvailable(
    JNIEnv *env, jclass clazz, jlong networkHandle, jstring label)
{
    (void)clazz;
    const char *lbl = label ? (*env)->GetStringUTFChars(env, label, NULL) : "net";

    pthread_mutex_lock(&g_lock);
    int family = g_remote_addr_len > 0 ? g_remote_addr.ss_family : AF_INET;
    int slot = -1;
    for (int i = 0; i < SRTLA_MAX_LINKS; i++) {
        if (g_links[i].active && g_links[i].network_handle == networkHandle) {
            slot = i;
            break;
        }
        if (slot < 0 && !g_links[i].active)
            slot = i;
    }
    if (slot >= 0 && !g_links[slot].active) {
        int fd = create_upstream_socket(family, networkHandle);
        if (fd >= 0) {
            g_links[slot].fd = fd;
            g_links[slot].network_handle = networkHandle;
            snprintf(g_links[slot].label, sizeof(g_links[slot].label), "%s", lbl ? lbl : "net");
            g_links[slot].active = true;
            LOGI("Added SRTLA link [%d]: %s (handle=%lld)",
                 slot, g_links[slot].label, (long long)networkHandle);
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (label && lbl)
        (*env)->ReleaseStringUTFChars(env, label, lbl);
}

JNIEXPORT void JNICALL
Java_com_obsproject_studio_ObsSrtlaHost_nativeOnNetworkLost(
    JNIEnv *env, jclass clazz, jlong networkHandle)
{
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SRTLA_MAX_LINKS; i++) {
        if (g_links[i].active && g_links[i].network_handle == networkHandle) {
            LOGI("Removed SRTLA link [%d]: %s (handle=%lld)",
                 i, g_links[i].label, (long long)networkHandle);
            close_link_locked(&g_links[i]);
        }
    }
    pthread_mutex_unlock(&g_lock);
}
