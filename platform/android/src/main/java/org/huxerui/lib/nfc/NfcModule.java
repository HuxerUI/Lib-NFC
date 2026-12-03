package org.huxerui.lib.nfc;

import android.Manifest;
import android.app.Activity;
import android.app.Application;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.nfc.FormatException;
import android.nfc.NdefMessage;
import android.nfc.NfcAdapter;
import android.nfc.Tag;
import android.nfc.TagLostException;
import android.nfc.tech.IsoDep;
import android.nfc.tech.Ndef;
import android.nfc.tech.NdefFormatable;
import android.nfc.tech.NfcV;
import android.nfc.tech.TagTechnology;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

import org.huxerui.HuxerUIPlatformChannel;
import org.huxerui.HuxerUIPlatformModule;
import org.huxerui.HuxerUIView;
import org.huxerui.PlatformPayload;

import java.io.IOException;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class NfcModule implements HuxerUIPlatformModule, Application.ActivityLifecycleCallbacks {
    public static final class AppFactory implements HuxerUIPlatformModule.Factory {
        @Override public HuxerUIPlatformModule create(Context context, PlatformPayload options,
                HuxerUIPlatformChannel.Events events) {
            return new NfcModule(context, null, events);
        }
    }

    public static final class WindowFactory implements HuxerUIPlatformModule.WindowFactory {
        @Override public HuxerUIPlatformModule create(HuxerUIView window, PlatformPayload options,
                HuxerUIPlatformChannel.Events events) {
            return new NfcModule(window.getContext(), activityFor(window.getContext()), events);
        }
    }

    static Activity activityFor(Context context) {
        while (context instanceof ContextWrapper) {
            if (context instanceof Activity) return (Activity) context;
            Context next = ((ContextWrapper) context).getBaseContext();
            if (next == context) break;
            context = next;
        }
        return null;
    }

    private static final ExecutorService closer = Executors.newSingleThreadExecutor();
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Context context;
    private final Activity activity;
    private final NfcAdapter adapter;
    private final HuxerUIPlatformChannel.Events events;
    private final ExecutorService worker;
    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context ignored, Intent intent) {
            int state = intent.getIntExtra(NfcAdapter.EXTRA_ADAPTER_STATE, NfcAdapter.STATE_OFF);
            if (state == NfcAdapter.STATE_OFF || state == NfcAdapter.STATE_TURNING_OFF) end("disabled");
        }
    };
    private HuxerUIPlatformChannel.Result discovery;
    private Operation operation;
    private TagLease tag;
    private long lease;
    private volatile long polling;
    private int mode;
    private boolean readerMode;
    private boolean listening;
    private boolean releasingTag;
    private boolean ended;

    private NfcModule(Context context, Activity activity, HuxerUIPlatformChannel.Events events) {
        this.context = context.getApplicationContext();
        this.activity = activity;
        this.events = events;
        adapter = NfcAdapter.getDefaultAdapter(context);
        worker = activity == null ? null : Executors.newSingleThreadExecutor();
    }

    @Override public HuxerUIPlatformChannel.Cancellation invoke(String method, PlatformPayload arguments,
            HuxerUIPlatformChannel.Result result) {
        if (method.equals("info")) {
            result.complete(PlatformPayload.string(adapter == null ? "absent" :
                    context.checkSelfPermission(Manifest.permission.NFC) != PackageManager.PERMISSION_GRANTED
                            ? "not-configured" : adapter.isEnabled() ? "ready" : "disabled"));
            return null;
        }
        if (method.equals("close")) {
            stop();
            if (worker != null) worker.execute(() -> closer.execute(() -> result.complete(PlatformPayload.nullValue())));
            else result.complete(PlatformPayload.nullValue());
            return null;
        }
        if (ended || activity == null) {
            fail(result, ended ? "closed" : "foreground", "The original NFC Activity is unavailable.", false);
            return null;
        }
        switch (method) {
            case "discover":
                return discover((int) arguments.requireInt64(), result);
            case "release":
                if (arguments.requireInt64() == lease) release();
                result.complete(PlatformPayload.nullValue());
                return null;
            case "execute":
                return execute(arguments, result);
            default:
                fail(result, "unsupported", "Unknown NFC request.", false);
                return null;
        }
    }

    private HuxerUIPlatformChannel.Cancellation discover(int selectedMode, HuxerUIPlatformChannel.Result result) {
        if (discovery != null || tag != null || operation != null || releasingTag) {
            fail(result, "busy", "The previous tag connection is in use.", false);
            return null;
        }
        if (adapter == null || !adapter.isEnabled()) {
            fail(result, adapter == null ? "unsupported" : "disabled", "NFC is unavailable.", false);
            return null;
        }
        if (context.checkSelfPermission(Manifest.permission.NFC) != PackageManager.PERMISSION_GRANTED) {
            fail(result, "not-configured", "Declare android.permission.NFC.", false);
            return null;
        }
        mode = selectedMode;
        discovery = result;
        if (!listening) {
            IntentFilter filter = new IntentFilter(NfcAdapter.ACTION_ADAPTER_STATE_CHANGED);
            if (Build.VERSION.SDK_INT >= 33) context.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
            else context.registerReceiver(receiver, filter);
            activity.getApplication().registerActivityLifecycleCallbacks(this);
            listening = true;
        }
        try {
            int flags = NfcAdapter.FLAG_READER_NFC_A | NfcAdapter.FLAG_READER_NFC_B;
            if (mode == 0) flags |= NfcAdapter.FLAG_READER_NFC_F | NfcAdapter.FLAG_READER_NFC_V |
                    NfcAdapter.FLAG_READER_NFC_BARCODE;
            if (mode == 2) flags = NfcAdapter.FLAG_READER_NFC_V;
            if (mode != 0) flags |= NfcAdapter.FLAG_READER_SKIP_NDEF_CHECK;
            long generation = ++polling;
            adapter.enableReaderMode(activity, found -> main.post(() -> accept(found, generation)), flags, null);
            readerMode = true;
        } catch (SecurityException error) {
            discovery = null;
            fail(result, "permission", error.toString(), false);
        } catch (IllegalStateException error) {
            discovery = null;
            fail(result, "foreground", error.toString(), false);
        }
        return () -> {
            if (discovery == result) {
                discovery = null;
                disablePolling();
            }
        };
    }

    private void accept(Tag found, long generation) {
        if (ended || generation != polling || discovery == null || tag != null) return;
        boolean hasNdef = Ndef.get(found) != null;
        IsoDep isoDep = mode == 1 ? IsoDep.get(found) : null;
        if ((mode == 1 && isoDep == null) || (mode == 2 && NfcV.get(found) == null)) return;
        tag = new TagLease(found, isoDep);
        Map<String, PlatformPayload> fields = new HashMap<>();
        fields.put("lease", PlatformPayload.int64(++lease));
        byte[] identifier = found.getId();
        fields.put("identifier", identifier == null ? PlatformPayload.nullValue() : PlatformPayload.bytes(identifier));
        fields.put("ndef", PlatformPayload.booleanValue(hasNdef));
        if (isoDep != null) {
            fields.put("apduSize", PlatformPayload.int64(isoDep.getMaxTransceiveLength()));
            fields.put("extended", PlatformPayload.booleanValue(isoDep.isExtendedLengthApduSupported()));
        }
        HuxerUIPlatformChannel.Result waiting = discovery;
        discovery = null;
        waiting.complete(PlatformPayload.object(fields));
    }

    private HuxerUIPlatformChannel.Cancellation execute(PlatformPayload arguments, HuxerUIPlatformChannel.Result result) {
        if (tag == null || arguments.requireField("lease").requireInt64() != lease) {
            fail(result, "lost", "The tag lease is no longer available.", false);
            return null;
        }
        if (operation != null) {
            fail(result, "busy", "The previous tag request is finishing.", false);
            return null;
        }
        int kind = (int) arguments.requireField("kind").requireInt64();
        int block = (int) arguments.requireField("block").requireInt64();
        byte[] data = arguments.requireField("data").requireBytes();
        Operation next = new Operation(tag, kind, block, data, result);
        operation = next;
        worker.execute(next::run);
        return next::cancel;
    }

    private static final class TagLease {
        final Tag tag;
        final IsoDep isoDep;
        // The worker opens the ISO-DEP connection once for the lifetime of this lease.
        boolean apduConnected;

        TagLease(Tag tag, IsoDep isoDep) {
            this.tag = tag;
            this.isoDep = isoDep;
        }
    }

    private final class Operation {
        final TagLease target;
        final int kind;
        final int block;
        final byte[] data;
        final HuxerUIPlatformChannel.Result result;
        private TagTechnology technology;
        volatile boolean canceled;
        boolean sent;

        Operation(TagLease target, int kind, int block, byte[] data, HuxerUIPlatformChannel.Result result) {
            this.target = target;
            this.kind = kind;
            this.block = block;
            this.data = data;
            this.result = result;
        }

        synchronized void cancel() {
            if (canceled) return;
            canceled = true;
            TagTechnology tech = technology;
            if (tech != null) closer.execute(() -> closeTech(tech));
        }

        void run() {
            PlatformPayload value = null;
            Problem failure = null;
            try {
                if (canceled) throw new Problem("closed", "The request was canceled.");
                value = transfer();
            } catch (Problem error) {
                failure = error;
            } catch (TagLostException | SecurityException error) {
                failure = new Problem("lost", error.toString());
            } catch (FormatException error) {
                failure = new Problem("ndef", error.toString());
            } catch (IOException | RuntimeException error) {
                failure = new Problem("io", error.toString());
            }
            finish(value, failure);
        }

        private synchronized void finish(PlatformPayload response, Problem error) {
            TagTechnology tech = technology;
            technology = null;
            if (tech != null && (tech != target.isoDep || !target.apduConnected)) {
                closer.execute(() -> {
                    closeTech(tech);
                    deliver(response, error);
                });
            } else {
                deliver(response, error);
            }
        }

        private void deliver(PlatformPayload response, Problem error) {
            main.post(() -> {
                if (operation == this) operation = null;
                if (canceled) return;
                if (error == null) result.complete(response);
                else fail(result, error.code, error.getMessage(), sent && (kind == 2 || kind == 3 || kind == 5), error.status);
            });
        }

        private synchronized void prepare(TagTechnology tech) throws Problem {
            if (tech == null) throw new Problem("unsupported", "This tag does not expose the requested technology.");
            if (canceled) throw new Problem("closed", "The request was canceled.");
            technology = tech;
        }

        void connect(TagTechnology tech) throws IOException, Problem {
            prepare(tech);
            tech.connect();
            if (canceled) throw new Problem("closed", "The request was canceled.");
        }

        PlatformPayload transfer() throws IOException, FormatException, Problem {
            if (kind <= 2) {
                Ndef ndef = Ndef.get(target.tag);
                if (ndef == null && kind == 0) {
                    Map<String, PlatformPayload> fields = new HashMap<>();
                    fields.put("format", PlatformPayload.int64(NdefFormatable.get(target.tag) == null ? 2 : 1));
                    return PlatformPayload.object(fields);
                }
                if (ndef == null) throw new Problem("not-formatted", "The tag has no recognized NDEF mapping.");
                connect(ndef);
                if (kind == 0) {
                    Map<String, PlatformPayload> fields = new HashMap<>();
                    fields.put("format", PlatformPayload.int64(0));
                    fields.put("writable", PlatformPayload.booleanValue(ndef.isWritable()));
                    fields.put("capacity", PlatformPayload.int64(ndef.getMaxSize()));
                    return PlatformPayload.object(fields);
                }
                if (kind == 1) {
                    NdefMessage message = ndef.getNdefMessage();
                    return PlatformPayload.bytes(message == null ? new byte[0] : message.toByteArray());
                }
                if (!ndef.isWritable()) throw new Problem("read-only", "The NDEF tag is read-only.");
                if (data.length > ndef.getMaxSize()) throw new Problem("capacity", "The NDEF message is too large.");
                NdefMessage message = new NdefMessage(data);
                sent = true;
                ndef.writeNdefMessage(message);
                return PlatformPayload.nullValue();
            }
            if (kind == 3) {
                IsoDep iso = target.isoDep;
                prepare(iso);
                if (!target.apduConnected) {
                    iso.connect();
                    target.apduConnected = true;
                }
                if (canceled) throw new Problem("closed", "The request was canceled.");
                sent = true;
                return PlatformPayload.bytes(iso.transceive(data));
            }
            NfcV iso = NfcV.get(target.tag);
            connect(iso);
            byte[] contents = blockTransfer(iso, false);
            if (kind == 4) return PlatformPayload.bytes(contents);
            if (data.length != contents.length) throw new Problem("argument", "Supply one full ISO 15693 block.");
            blockTransfer(iso, true);
            return PlatformPayload.nullValue();
        }

        byte[] blockTransfer(NfcV iso, boolean write) throws IOException, Problem {
            boolean extended = block > 255;
            byte[] uid = target.tag.getId();
            if (uid.length != 8) throw new Problem("unsupported", "Expected an eight-byte ISO 15693 identifier.");
            byte[] command = new byte[2 + uid.length + (extended ? 2 : 1) + (write ? data.length : 0)];
            command[0] = 0x22;
            command[1] = (byte) ((extended ? 0x30 : 0x20) + (write ? 1 : 0));
            System.arraycopy(uid, 0, command, 2, uid.length);
            command[10] = (byte) block;
            if (extended) command[11] = (byte) (block >>> 8);
            if (write) {
                System.arraycopy(data, 0, command, extended ? 12 : 11, data.length);
                sent = true;
            }
            byte[] response = iso.transceive(command);
            if (response.length == 0) throw new Problem("io", "Missing ISO 15693 response.");
            if ((response[0] & 1) != 0) {
                throw new Problem("rejected", "The tag rejected the block command.",
                        response.length > 1 ? response[1] & 255 : -1);
            }
            return Arrays.copyOfRange(response, 1, response.length);
        }
    }

    private static final class Problem extends Exception {
        final String code;
        final int status;
        Problem(String code, String message) { this(code, message, -1); }
        Problem(String code, String message, int status) { super(message); this.code = code; this.status = status; }
    }

    static void fail(HuxerUIPlatformChannel.Result result, String code, String message, boolean sent) {
        fail(result, code, message, sent, -1);
    }

    private static void fail(HuxerUIPlatformChannel.Result result, String code, String message, boolean sent, int status) {
        Map<String, PlatformPayload> details = new HashMap<>();
        details.put("sent", PlatformPayload.booleanValue(sent));
        if (status >= 0) details.put("status", PlatformPayload.int64(status));
        result.fail("nfc/" + code, message, PlatformPayload.object(details));
    }

    private static void closeTech(TagTechnology tech) {
        if (tech == null) return;
        try { tech.close(); } catch (IOException | RuntimeException ignored) {}
    }

    private void disablePolling() {
        ++polling;
        if (readerMode) {
            readerMode = false;
            try { adapter.disableReaderMode(activity); } catch (RuntimeException ignored) {}
        }
    }

    private void release() {
        TagLease previous = tag;
        tag = null;
        if (operation != null) operation.cancel();
        disablePolling();
        if (previous != null && previous.isoDep != null) {
            releasingTag = true;
            // Drain I/O and any cancellation close before permitting discovery to acquire another tag.
            worker.execute(() -> closer.execute(() -> {
                if (previous.apduConnected) closeTech(previous.isoDep);
                main.post(() -> releasingTag = false);
            }));
        }
    }

    private void stop() {
        if (ended) return;
        ended = true;
        discovery = null;
        release();
        if (listening) {
            context.unregisterReceiver(receiver);
            activity.getApplication().unregisterActivityLifecycleCallbacks(this);
            listening = false;
        }
    }

    private void end(String code) {
        if (ended) return;
        stop();
        events.emit("closed", PlatformPayload.string(code));
    }

    @Override public void dispose() {
        stop();
        if (worker != null) worker.shutdown();
    }

    @Override public void onActivityPaused(Activity changed) { if (changed == activity) end("background"); }
    @Override public void onActivityDestroyed(Activity changed) { if (changed == activity) end("closed"); }
    @Override public void onActivityCreated(Activity changed, Bundle state) {}
    @Override public void onActivityStarted(Activity changed) {}
    @Override public void onActivityResumed(Activity changed) {}
    @Override public void onActivityStopped(Activity changed) {}
    @Override public void onActivitySaveInstanceState(Activity changed, Bundle state) {}
}
