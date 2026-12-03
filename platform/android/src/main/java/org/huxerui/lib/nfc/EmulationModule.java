package org.huxerui.lib.nfc;

import android.app.Activity;
import android.app.Application;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.content.res.XmlResourceParser;
import android.nfc.NfcAdapter;
import android.nfc.cardemulation.CardEmulation;
import android.nfc.cardemulation.HostApduService;
import android.os.Build;
import android.os.Bundle;

import org.huxerui.HuxerUIPlatformChannel;
import org.huxerui.HuxerUIPlatformModule;
import org.huxerui.HuxerUIView;
import org.huxerui.PlatformPayload;
import org.xmlpull.v1.XmlPullParser;

import java.util.HashMap;
import java.util.HashSet;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

public final class EmulationModule implements HuxerUIPlatformModule, Application.ActivityLifecycleCallbacks {
    public static final class AppFactory implements HuxerUIPlatformModule.Factory {
        @Override public HuxerUIPlatformModule create(Context context, PlatformPayload options,
                HuxerUIPlatformChannel.Events events) {
            return new EmulationModule(context, null, events);
        }
    }

    public static final class WindowFactory implements HuxerUIPlatformModule.WindowFactory {
        @Override public HuxerUIPlatformModule create(HuxerUIView window, PlatformPayload options,
                HuxerUIPlatformChannel.Events events) {
            return new EmulationModule(window.getContext(), NfcModule.activityFor(window.getContext()), events);
        }
    }

    private static final String ANDROID = "http://schemas.android.com/apk/res/android";
    private static EmulationModule active;
    static EmulationModule active() { return active; }

    private final Context context;
    private final Activity activity;
    private final HuxerUIPlatformChannel.Events events;
    private final ComponentName component;
    private final NfcAdapter adapter;
    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context ignored, Intent intent) {
            if (intent.getIntExtra(NfcAdapter.EXTRA_ADAPTER_STATE, NfcAdapter.STATE_OFF) != NfcAdapter.STATE_ON) {
                end("disabled");
            }
        }
    };
    private CardEmulation emulation;
    private NfcHostApduService peer;
    private long counter;
    private long request;
    private boolean listening;

    private EmulationModule(Context context, Activity activity, HuxerUIPlatformChannel.Events events) {
        this.context = context.getApplicationContext();
        this.activity = activity;
        this.events = events;
        component = new ComponentName(context, NfcHostApduService.class);
        adapter = NfcAdapter.getDefaultAdapter(context);
    }

    private boolean supported() {
        return adapter != null && context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_NFC_HOST_CARD_EMULATION);
    }

    private Set<String> declaredAids() {
        PackageManager packages = context.getPackageManager();
        Set<String> aids = new HashSet<>();
        try {
            ServiceInfo info = packages.getServiceInfo(component, PackageManager.GET_META_DATA);
            if (!info.exported || !"android.permission.BIND_NFC_SERVICE".equals(info.permission)) return aids;
            try (XmlResourceParser xml = info.loadXmlMetaData(packages, HostApduService.SERVICE_META_DATA)) {
                if (xml == null) return aids;
                while (xml.next() != XmlPullParser.END_DOCUMENT) {
                    if (xml.getEventType() == XmlPullParser.START_TAG && "aid-filter".equals(xml.getName())) {
                        String aid = xml.getAttributeValue(ANDROID, "name");
                        if (aid != null) aids.add(aid.toUpperCase(Locale.ROOT));
                    }
                }
            }
        } catch (Exception ignored) {
            aids.clear();
        }
        return aids;
    }

    private static String hex(byte[] aid) {
        StringBuilder result = new StringBuilder(aid.length * 2);
        for (byte value : aid) {
            result.append("0123456789ABCDEF".charAt((value >> 4) & 15));
            result.append("0123456789ABCDEF".charAt(value & 15));
        }
        return result.toString();
    }

    @Override public HuxerUIPlatformChannel.Cancellation invoke(String method, PlatformPayload arguments,
            HuxerUIPlatformChannel.Result result) {
        switch (method) {
            case "info":
                result.complete(PlatformPayload.string(!supported() ? "absent" : !adapter.isEnabled() ? "disabled" :
                        declaredAids().isEmpty() ? "not-configured" : "ready"));
                break;
            case "start":
                start(arguments, result);
                break;
            case "respond":
                if (peer != null && request != 0 && request == arguments.requireField("id").requireInt64()) {
                    request = 0;
                    try {
                        peer.sendResponseApdu(arguments.requireField("data").requireBytes());
                    } catch (RuntimeException error) {
                        linkEnded(peer);
                    }
                }
                result.complete(PlatformPayload.nullValue());
                break;
            case "close":
                stop();
                result.complete(PlatformPayload.nullValue());
                break;
            default:
                NfcModule.fail(result, "unsupported", "Unknown card emulation request.", false);
        }
        return null;
    }

    private void start(PlatformPayload arguments, HuxerUIPlatformChannel.Result result) {
        if (!supported() || !adapter.isEnabled() || activity == null) {
            NfcModule.fail(result, !supported() ? "unsupported" : activity == null ? "foreground" : "disabled",
                    "Card emulation is unavailable.", false);
            return;
        }
        if (active != null) {
            NfcModule.fail(result, "busy", "A card emulation session is active.", false);
            return;
        }
        Set<String> declared = declaredAids();
        for (PlatformPayload aid : arguments.elements()) {
            if (!declared.contains(hex(aid.requireBytes()))) {
                NfcModule.fail(result, "not-configured", "Declare each requested AID in the host service metadata.", false);
                return;
            }
        }
        try {
            emulation = CardEmulation.getInstance(adapter);
            if (!emulation.setPreferredService(activity, component)) {
                NfcModule.fail(result, "permission", "The system declined the foreground card route.", false);
                return;
            }
            active = this;
            activity.getApplication().registerActivityLifecycleCallbacks(this);
            IntentFilter filter = new IntentFilter(NfcAdapter.ACTION_ADAPTER_STATE_CHANGED);
            if (Build.VERSION.SDK_INT >= 33) context.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
            else context.registerReceiver(receiver, filter);
            listening = true;
            result.complete(PlatformPayload.nullValue());
        } catch (RuntimeException error) {
            stop();
            NfcModule.fail(result, "foreground", error.toString(), false);
        }
    }

    boolean receive(NfcHostApduService source, byte[] bytes) {
        if (active != this || request != 0) return false;
        peer = source;
        request = ++counter;
        Map<String, PlatformPayload> payload = new HashMap<>();
        payload.put("id", PlatformPayload.int64(request));
        payload.put("data", PlatformPayload.bytes(bytes));
        events.emit("apdu", PlatformPayload.object(payload));
        return true;
    }

    void linkEnded(NfcHostApduService source) {
        if (active == this && peer == source) {
            peer = null;
            request = 0;
            events.emit("link-ended");
        }
    }

    private void stop() {
        if (active != this) return;
        active = null;
        peer = null;
        request = 0;
        activity.getApplication().unregisterActivityLifecycleCallbacks(this);
        if (listening) {
            context.unregisterReceiver(receiver);
            listening = false;
        }
        try { emulation.unsetPreferredService(activity); } catch (RuntimeException ignored) {}
    }

    private void end(String code) {
        if (active != this) return;
        stop();
        events.emit("closed", PlatformPayload.string(code));
    }

    @Override public void dispose() { stop(); }
    @Override public void onActivityPaused(Activity changed) { if (changed == activity) end("background"); }
    @Override public void onActivityDestroyed(Activity changed) { if (changed == activity) end("closed"); }
    @Override public void onActivityCreated(Activity changed, Bundle state) {}
    @Override public void onActivityStarted(Activity changed) {}
    @Override public void onActivityResumed(Activity changed) {}
    @Override public void onActivityStopped(Activity changed) {}
    @Override public void onActivitySaveInstanceState(Activity changed, Bundle state) {}
}
