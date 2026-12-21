// Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
package zygone;

import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.util.Log;
import java.io.IOException;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

/**
 * Services of system_server that native services wait for while it is gone. A process of its own, with
 * the life of a takeover: zygone starts it before Android's UI stops, writes a byte into its standard
 * input once that is gone, and it ends when the other end of that pipe closes. Android adds its own
 * services again when it starts.
 */
public final class StandIn {
    public static void main(String[] args) throws IOException, ReflectiveOperationException {
        if (System.in.read() < 0)
            return;
        add("permission", new Permission());
        // Recording asks it too, and waits for it with no end: audioserver's watchdog then aborts it.
        try {
            add("appops", new AppOps());
        } catch (ReflectiveOperationException | RuntimeException e) {
            Log.e("zygone", "no appops stand-in: " + e);
        }
        // Samsung's SurfaceFlinger asks it for more speed while it draws, and waits 5 seconds each time
        // that nobody is there: 3 frames in 14 seconds on a Galaxy S10. It only has to be there.
        add("CustomFrequencyManagerService", new Binder());
        while (System.in.read() >= 0) {
        }
    }

    private static void add(String name, IBinder service) throws ReflectiveOperationException {
        Class.forName("android.os.ServiceManager").getMethod("addService", String.class, IBinder.class)
                .invoke(null, name, service);
    }

    /**
     * audioserver asks it before every sound, and its own watchdog aborts it when no answer comes.
     * After a few of those, Android rolls back its system updates on the way back and reboots the phone.
     *
     * It says that only root and the system may do something, and that nobody belongs to an app. With no
     * app, audioserver does not go on to ask "appops", which is gone too.
     */
    private static final class Permission extends Binder {
        private static final int CHECK_PERMISSION = 1, NOTE_OP = 2, GET_PACKAGES_FOR_UID = 3,
                IS_RUNTIME_PERMISSION = 4, GET_PACKAGE_UID = 5;
        private static final int ROOT_UID = 0, SYSTEM_UID = 1000, MODE_ERRORED = 2;

        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            if (code < CHECK_PERMISSION || code > GET_PACKAGE_UID)
                return super.onTransact(code, data, reply, flags);
            data.enforceInterface("android.os.IPermissionController");
            int answer = 0; // no packages, and not a runtime permission
            if (code == CHECK_PERMISSION) {
                data.readString(); // which one
                data.readInt(); // of which process
                int uid = data.readInt();
                answer = uid == ROOT_UID || uid == SYSTEM_UID ? 1 : 0;
            } else if (code == NOTE_OP) {
                answer = MODE_ERRORED;
            } else if (code == GET_PACKAGE_UID) {
                answer = -1;
            }
            reply.writeNoException();
            reply.writeInt(answer);
            return true;
        }
    }

    /**
     * audioserver asks it when something records: whether the app may, and to be told when that changes.
     * Everything is allowed. The codes come from Android's own stub, so they are the ones of this Android,
     * and the answer is made from the return type of the method asked, so no layout is guessed here.
     * Only the system and root record through zygone, and the one who asked to record is the guest.
     */
    private static final class AppOps extends Binder {
        private static final int MODE_ALLOWED = 0, OP_RECORD_AUDIO = 27;
        private final Map<Integer, Method> methods = new HashMap<>();
        private final Set<String> told = new HashSet<>();
        private final Constructor<?> noted;

        AppOps() throws ReflectiveOperationException {
            Class<?> service = Class.forName("com.android.internal.app.IAppOpsService");
            Class<?> stub = Class.forName("com.android.internal.app.IAppOpsService$Stub");
            for (Field field : stub.getDeclaredFields()) {
                if (!field.getName().startsWith("TRANSACTION_"))
                    continue;
                field.setAccessible(true);
                String name = field.getName().substring("TRANSACTION_".length());
                for (Method method : service.getMethods()) {
                    if (method.getName().equals(name)) {
                        methods.put(field.getInt(null), method);
                        break;
                    }
                }
            }
            Constructor<?> made = null;
            try {
                made = Class.forName("android.app.SyncNotedAppOp")
                        .getDeclaredConstructor(int.class, int.class, String.class, String.class);
                made.setAccessible(true);
            } catch (ReflectiveOperationException e) {
                Log.e("zygone", "appops: no SyncNotedAppOp to answer with: " + e);
            }
            noted = made;
        }

        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            Method method = methods.get(code);
            if (method == null)
                return super.onTransact(code, data, reply, flags);
            synchronized (told) {
                if (told.add(method.getName()))
                    Log.i("zygone", "appops: " + method.getName() + " allowed");
            }
            if (reply == null) // one way
                return true;
            reply.writeNoException();
            Class<?> type = method.getReturnType();
            if (type == void.class) {
                return true;
            } else if (type == int.class) {
                reply.writeInt(MODE_ALLOWED);
            } else if (type == boolean.class) {
                reply.writeInt(0);
            } else if (type == long.class) {
                reply.writeLong(0);
            } else if (type.isArray()) {
                reply.writeInt(-1);
            } else if (type.getName().equals("android.app.SyncNotedAppOp") && noted != null) {
                try {
                    Parcel op = Parcel.obtain();
                    ((android.os.Parcelable) noted.newInstance(MODE_ALLOWED, OP_RECORD_AUDIO, null, "android"))
                            .writeToParcel(op, 0);
                    reply.writeInt(1);
                    reply.appendFrom(op, 0, op.dataSize());
                    op.recycle();
                } catch (ReflectiveOperationException | RuntimeException e) {
                    reply.writeInt(0);
                }
            } else {
                reply.writeInt(0); // nothing, for a parcelable or a list
            }
            return true;
        }
    }
}
