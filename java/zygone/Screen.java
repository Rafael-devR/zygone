// Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
package zygone;

import android.content.Context;
import android.graphics.PixelFormat;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.view.Surface;
import android.view.SurfaceControl;

/**
 * A fullscreen SurfaceFlinger layer with no app behind it, for the Wayland server in libzygone.so.
 * zygone starts this with app_process. It needs no Activity and no system_server, and SurfaceFlinger
 * drops the layer when the process ends.
 *
 * usage: Screen LIB LISTEN_FD CONTROL_FD WIDTH HEIGHT HZ WIDTH_MM HEIGHT_MM EMPTY_MS TOP SPEAKER_FD TURN ZOOM
 * SETTINGS_FD CUTOUT
 */
public final class Screen {
    private static SurfaceControl layer;
    private static PowerManager.WakeLock awake;
    private static int backlight = -1; // 0 to 255 while the panel is ours, else -1: Android's UI runs

    public static void main(String[] args) throws Exception {
        int[] n = new int[args.length];
        for (int i = 1; i < args.length; i++)
            n[i] = Integer.parseInt(args[i]);
        System.load(args[0]);
        leaveWithSurfaceFlinger();
        // No buffer yet and not visible: Android stays on the panel until show().
        layer = new SurfaceControl.Builder().setName("zygone").setBufferSize(n[3], n[4])
                .setFormat(PixelFormat.RGBA_8888).setOpaque(true).build();
        boolean served = serve(new Surface(layer), n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8], n[9], n[10],
                n[11], n[12], n[13], n[14], n[15]);
        System.exit(served ? 0 : 1);
    }

    /**
     * Without this, a SurfaceFlinger that died and came back finds this process still serving, and zygone still
     * holding the touchscreen for it: Android is back with no touch. Ending here ends the visit, which gives the
     * touchscreen and keys back. Halted, not exited: anything that waits on the dead SurfaceFlinger would wait.
     */
    private static void leaveWithSurfaceFlinger() {
        try {
            IBinder flinger = (IBinder) Class.forName("android.os.ServiceManager")
                    .getMethod("checkService", String.class).invoke(null, "SurfaceFlinger");
            if (flinger == null)
                throw new IllegalStateException("no SurfaceFlinger service");
            flinger.linkToDeath(() -> {
                System.err.println("SurfaceFlinger is gone");
                pin(0); // audioserver's, so it still answers
                Runtime.getRuntime().halt(1);
            }, 0);
        } catch (ReflectiveOperationException | RuntimeException | android.os.RemoteException e) {
            System.err.println("a SurfaceFlinger that dies would keep the touchscreen: " + e);
        }
    }

    private static native boolean serve(Surface surface, int listenFd, int controlFd, int width, int height,
                                        int hz, int widthMm, int heightMm, int emptyMs, int top, int speakerFd,
                                        int turn, int zoom, int settingsFd, int cutout, int micFd);

    /**
     * Called by serve() when the panel is ours. backlight is 0 to 255, or -1 when Android's UI still
     * runs and takes care of it.
     */
    private static void show(int backlight) throws Exception {
        Screen.backlight = backlight;
        SurfaceControl.Transaction t = new SurfaceControl.Transaction();
        // Hidden API: a layer with no parent has to be put on a display's layer stack. 0 is the built-in one.
        SurfaceControl.Transaction.class.getMethod("setLayerStack", SurfaceControl.class, int.class)
                .invoke(t, layer, 0);
        t.setLayer(layer, Integer.MAX_VALUE - 1).setVisibility(layer, true).apply();
        if (backlight < 0) {
            stayAwake();
            return;
        }
        String way = Backlight.set(backlight);
        System.err.println(way == null ? "no way to set the backlight" : "backlight " + backlight + ", " + way);
    }

    /** Called by serve() when Android's UI shows again over a guest that stays: only with Android's UI up. */
    private static void hide() {
        new SurfaceControl.Transaction().setVisibility(layer, false).apply();
        if (awake != null && awake.isHeld())
            awake.release(); // Android turns the panel off again as it likes
    }

    /** Called by serve() for the power key, while Android's UI is gone. -1 is off, else the backlight. */
    private static void power(int backlight) throws Exception {
        if (backlight < 0)
            Backlight.set(0);
        Backlight.power(backlight >= 0);
        if (backlight >= 0)
            Backlight.set(Screen.backlight >= 0 ? Screen.backlight : backlight); // the panel loses it when off
    }

    /**
     * Called by serve() for the menu's brightness, in percent: sets it, or with 0 only reads it. Returns the
     * panel's brightness in percent, or 0 when it is not known. With Android's UI up it goes through Android's
     * display service, which keeps it as its own setting; while the panel is ours, straight to the panel.
     * Percent is on Android's own slider's curve, so a step looks as large at both ends.
     */
    private static int brightness(int percent) {
        try {
            if (backlight < 0) {
                Object display = displayManager();
                if (percent > 0)
                    display.getClass().getMethod("setBrightness", int.class, float.class).invoke(display, 0,
                            linear(percent));
                return slider((Float) display.getClass().getMethod("getBrightness", int.class).invoke(display, 0));
            }
            if (percent > 0) {
                backlight = Math.max(1, Math.round(linear(percent) * 255));
                Backlight.set(backlight);
            }
            return slider(backlight / 255f);
        } catch (Exception e) {
            // shortcut: Android 10 and 11 have no setBrightness, so their menu shows no brightness; add the
            // brightness setting there if someone runs one.
            System.err.println("brightness: " + e);
            return 0;
        }
    }

    private static Object displayManager() throws ReflectiveOperationException {
        Object binder = Class.forName("android.os.ServiceManager").getMethod("checkService", String.class)
                .invoke(null, "display");
        if (binder == null)
            throw new IllegalStateException("no display service");
        return Class.forName("android.hardware.display.IDisplayManager$Stub")
                .getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
    }

    // BrightnessUtils in Android's SettingsLib: its slider is on a gamma curve, a hybrid log-gamma one.
    private static final double R = 0.5, A = 0.17883277, B = 0.28466892, C = 0.55991073;

    private static float linear(int percent) {
        double v = percent / 100.0;
        return (float) ((v <= R ? (v / R) * (v / R) : Math.exp((v - C) / A) + B) / 12);
    }

    private static int slider(float linear) {
        double ret = linear * 12;
        double v = ret <= 1 ? R * Math.sqrt(ret) : A * Math.log(ret - B) + C;
        return (int) Math.max(1, Math.min(100, Math.round(v * 100)));
    }

    private static final int STREAM_MUSIC = 3;
    private static final int SPEAKER = 0x2; // AudioSystem.DEVICE_OUT_SPEAKER
    private static int pinnedFrom = -1;     // the speaker's step before pin(1)

    /**
     * Called by serve() while the guest's desktop has the volume keys: Android's media volume on the speaker is
     * held at its top step, so the desktop's own volume is the only one, and its 100% is the phone's. 0 puts back
     * what was there. Through AudioSystem, which works without system_server and saves nothing: AudioService
     * puts its own level back at the next change if this process dies. Headphones are left alone, as Android's
     * hearing limit is in AudioService.
     */
    private static void pin(int on) {
        try {
            Class<?> audio = Class.forName("android.media.AudioSystem");
            java.lang.reflect.Method get = audio.getMethod("getStreamVolumeIndex", int.class, int.class);
            if (on != 0 && pinnedFrom < 0) {
                pinnedFrom = (Integer) get.invoke(null, STREAM_MUSIC, SPEAKER);
                int step = pinnedFrom;
                while (step < 100 && setSpeaker(audio, step + 1) == 0)
                    step++; // audioserver refuses a step past the top
                System.err.println("media volume on the speaker: " + pinnedFrom + " held at " + step);
            } else if (on == 0 && pinnedFrom >= 0) {
                setSpeaker(audio, pinnedFrom);
                System.err.println("media volume on the speaker: back to " + pinnedFrom);
                pinnedFrom = -1;
            }
        } catch (ReflectiveOperationException e) {
            System.err.println("Android's media volume is left as it is: " + e); // two volumes then, as before
        }
    }

    /** The speaker's media volume step. Android 16 added whether the stream is muted, and Zygone's is not. */
    private static int setSpeaker(Class<?> audio, int index) throws ReflectiveOperationException {
        try {
            return (Integer) audio.getMethod("setStreamVolumeIndexAS", int.class, int.class, boolean.class, int.class)
                    .invoke(null, STREAM_MUSIC, index, false, SPEAKER);
        } catch (NoSuchMethodException beforeAndroid16) {
            return (Integer) audio.getMethod("setStreamVolumeIndexAS", int.class, int.class, int.class)
                    .invoke(null, STREAM_MUSIC, index, SPEAKER);
        }
    }

    /** Called by serve() at most every 100 ms while a finger is on the guest. */
    private static void touched() {
        Power.interaction();
    }

    /** Android gets no touches while the guest is shown, and would turn the panel off. */
    @SuppressWarnings("deprecation") // the replacement is a window flag, and there is no window
    private static void stayAwake() {
        if (awake != null) { // shown again after hide()
            awake.acquire();
            return;
        }
        try {
            Looper.prepareMainLooper();
            Class<?> thread = Class.forName("android.app.ActivityThread");
            Object main = thread.getMethod("systemMain").invoke(null);
            Context context = (Context) thread.getMethod("getSystemContext").invoke(main);
            awake = ((PowerManager) context.getSystemService(Context.POWER_SERVICE)).newWakeLock(
                    PowerManager.SCREEN_BRIGHT_WAKE_LOCK | PowerManager.ACQUIRE_CAUSES_WAKEUP, "zygone:screen");
            awake.acquire(); // until this process ends, or hide()
        } catch (ReflectiveOperationException | RuntimeException e) {
            System.err.println("the panel may turn itself off: " + e);
        }
    }
}
