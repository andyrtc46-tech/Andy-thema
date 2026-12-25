/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.util.Log;

import java.io.IOException;
import java.net.DatagramSocket;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Manages Android multi-network bonding (Wi-Fi, Cellular, Ethernet) and the
 * lifecycle of the local SRTLA UDP proxy used for {@code srtla://} streams.
 *
 * OBS connects its standard SRT output to {@code srt://127.0.0.1:<localPort>}
 * while this host requests simultaneous network transports and notifies the
 * native SRTLA sender so packets can be aggregated across links.
 */
public final class ObsSrtlaHost {
    private static final String TAG = "OBS-srtla";
    public static final int DEFAULT_LOCAL_PORT = 4999;

    private static final int[] TRACKED_TRANSPORTS = {
        NetworkCapabilities.TRANSPORT_WIFI,
        NetworkCapabilities.TRANSPORT_CELLULAR,
        NetworkCapabilities.TRANSPORT_ETHERNET,
    };

    private static final AtomicBoolean sRunning = new AtomicBoolean(false);
    private static final Map<Long, Network> sNetworks = new ConcurrentHashMap<>();
    private static final Map<Long, String> sNetworkLabels = new ConcurrentHashMap<>();
    private static final List<ConnectivityManager.NetworkCallback> sCallbacks =
        Collections.synchronizedList(new ArrayList<>());

    private static ConnectivityManager sConnectivityManager;
    private static volatile int sLocalPort = DEFAULT_LOCAL_PORT;
    private static volatile String sRemoteHost = "";
    private static volatile int sRemotePort = 0;
    private static final boolean sNativeLoaded;

    static {
        boolean loaded = false;
        try {
            System.loadLibrary("srtla");
            loaded = true;
        } catch (UnsatisfiedLinkError e) {
            Log.w(TAG, "Native libsrtla not bundled yet; multi-network host running in standby mode");
        }
        sNativeLoaded = loaded;
    }

    private ObsSrtlaHost() {}

    public static boolean isNativeAvailable() {
        return sNativeLoaded;
    }

    /**
     * Rewrites {@code srtla://host:port?query} into {@code srt://127.0.0.1:<localPort>?query}
     * so OBS's built-in SRT output streams through the local SRTLA proxy.
     * Returns the original URL unchanged if it does not use the {@code srtla://} scheme.
     */
    public static String rewriteToLocalSrtUrl(String url, int localPort) {
        if (url == null || !url.startsWith("srtla://")) {
            return url;
        }
        int port = localPort > 0 ? localPort : DEFAULT_LOCAL_PORT;
        int queryIdx = url.indexOf('?');
        String query = queryIdx >= 0 ? url.substring(queryIdx) : "";
        return "srt://127.0.0.1:" + port + query;
    }

    // Native JNI bridge (implemented when libsrtla is bundled)
    private static native boolean nativeStart(String remoteHost, int remotePort, int localPort);
    private static native void nativeStop();
    private static native void nativeOnNetworkAvailable(long networkHandle, String label);
    private static native void nativeOnNetworkLost(long networkHandle);

    public static boolean isRunning() {
        return sRunning.get();
    }

    public static int getLocalPort() {
        return sLocalPort;
    }

    public static String getRemoteHost() {
        return sRemoteHost;
    }

    public static int getRemotePort() {
        return sRemotePort;
    }

    public static int getActiveNetworkCount() {
        return sNetworks.size();
    }

    public static String[] getActiveNetworkLabels() {
        return sNetworkLabels.values().toArray(new String[0]);
    }

    /**
     * Starts requesting simultaneous network transports and starts the local
     * SRTLA proxy targeting {@code remoteHost:remotePort}.
     */
    public static synchronized boolean start(
            Context context, String remoteHost, int remotePort, int localPort) {
        if (context == null || remoteHost == null || remoteHost.isEmpty() || remotePort <= 0) {
            Log.e(TAG, "Invalid SRTLA parameters");
            return false;
        }
        if (sRunning.get()) {
            stop();
        }

        sConnectivityManager =
            (ConnectivityManager) context.getApplicationContext().getSystemService(Context.CONNECTIVITY_SERVICE);
        if (sConnectivityManager == null) {
            Log.e(TAG, "ConnectivityManager unavailable");
            return false;
        }

        sRemoteHost = remoteHost;
        sRemotePort = remotePort;
        sLocalPort = localPort > 0 ? localPort : DEFAULT_LOCAL_PORT;
        sRunning.set(true);

        if (sNativeLoaded && !nativeStart(sRemoteHost, sRemotePort, sLocalPort)) {
            Log.e(TAG, "nativeStart failed");
            sRunning.set(false);
            return false;
        }

        registerTransportCallbacks();
        Log.i(TAG, "SRTLA host started: 127.0.0.1:" + sLocalPort + " -> " + sRemoteHost + ":" + sRemotePort);
        return true;
    }

    /**
     * Stops the SRTLA proxy and releases all requested network callbacks.
     */
    public static synchronized void stop() {
        if (!sRunning.getAndSet(false)) {
            return;
        }

        if (sNativeLoaded) {
            nativeStop();
        }

        if (sConnectivityManager != null) {
            synchronized (sCallbacks) {
                for (ConnectivityManager.NetworkCallback cb : sCallbacks) {
                    try {
                        sConnectivityManager.unregisterNetworkCallback(cb);
                    } catch (IllegalArgumentException ignored) {
                        // Already unregistered
                    }
                }
                sCallbacks.clear();
            }
        }
        sNetworks.clear();
        sNetworkLabels.clear();
        sRemoteHost = "";
        sRemotePort = 0;
        Log.i(TAG, "SRTLA host stopped");
    }

    /**
     * Binds an existing native UDP socket file descriptor to a tracked Android Network.
     */
    public static boolean bindFdToNetwork(int fd, long networkHandle) {
        if (fd < 0) {
            return false;
        }
        Network network = sNetworks.get(networkHandle);
        if (network == null) {
            return false;
        }
        ParcelFileDescriptor pfd = ParcelFileDescriptor.adoptFd(fd);
        try {
            network.bindSocket(pfd.getFileDescriptor());
            return true;
        } catch (IOException e) {
            Log.w(TAG, "Failed to bind fd " + fd + " to network " + networkHandle + ": " + e.getMessage());
            return false;
        } finally {
            // Detach so Java GC does not close the native socket owned by C/C++ code.
            pfd.detachFd();
        }
    }

    /**
     * Binds a Java DatagramSocket to a tracked Android Network.
     */
    public static boolean bindSocketToNetwork(DatagramSocket socket, long networkHandle) {
        if (socket == null) {
            return false;
        }
        Network network = sNetworks.get(networkHandle);
        if (network == null) {
            return false;
        }
        try {
            network.bindSocket(socket);
            return true;
        } catch (IOException e) {
            Log.w(TAG, "Failed to bind DatagramSocket to network " + networkHandle + ": " + e.getMessage());
            return false;
        }
    }

    public static long[] getActiveNetworkHandles() {
        List<Long> keys = new ArrayList<>(sNetworks.keySet());
        long[] out = new long[keys.size()];
        for (int i = 0; i < keys.size(); i++) {
            out[i] = keys.get(i);
        }
        return out;
    }

    private static void registerTransportCallbacks() {
        for (final int transport : TRACKED_TRANSPORTS) {
            final String label = transportLabel(transport);
            NetworkRequest request = new NetworkRequest.Builder()
                .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                .addTransportType(transport)
                .build();

            ConnectivityManager.NetworkCallback callback = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    long handle = networkHandle(network);
                    sNetworks.put(handle, network);
                    sNetworkLabels.put(handle, label);
                    if (sNativeLoaded) {
                        nativeOnNetworkAvailable(handle, label);
                    }
                    Log.i(TAG, "Network available: " + label + " (handle=" + handle + ")");
                }

                @Override
                public void onLost(Network network) {
                    long handle = networkHandle(network);
                    sNetworks.remove(handle);
                    sNetworkLabels.remove(handle);
                    if (sNativeLoaded) {
                        nativeOnNetworkLost(handle);
                    }
                    Log.i(TAG, "Network lost: " + label + " (handle=" + handle + ")");
                }
            };

            try {
                sConnectivityManager.requestNetwork(request, callback);
                sCallbacks.add(callback);
            } catch (RuntimeException e) {
                Log.w(TAG, "Could not request network " + label + ": " + e.getMessage());
            }
        }
    }

    private static long networkHandle(Network network) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            return network.getNetworkHandle();
        }
        return network.hashCode();
    }

    private static String transportLabel(int transport) {
        switch (transport) {
        case NetworkCapabilities.TRANSPORT_WIFI:
            return "wifi";
        case NetworkCapabilities.TRANSPORT_CELLULAR:
            return "cellular";
        case NetworkCapabilities.TRANSPORT_ETHERNET:
            return "ethernet";
        default:
            return "other";
        }
    }
}
