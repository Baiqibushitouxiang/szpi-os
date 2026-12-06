package org.szpi.companion;

import android.annotation.SuppressLint;
import android.bluetooth.*;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;

import java.io.IOException;
import java.security.SecureRandom;
import java.util.HashSet;
import java.util.Set;
import java.util.UUID;
import okhttp3.Call;
import okhttp3.Callback;
import okhttp3.OkHttpClient;
import okhttp3.Response;

@SuppressLint("MissingPermission")
final class BleSession extends BluetoothGattCallback {
    static final UUID SERVICE = UUID.fromString("00000100-1ab4-4b25-98a9-e50e24dcca9e");
    static final UUID VALUE = UUID.fromString("00000200-1ab4-4b25-98a9-e50e24dcca9e");
    static final UUID CCCD = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");

    interface Ui { void update(String status, boolean closed); }
    private enum Phase { CONNECT, DISCOVER, SUBSCRIBE, ACK, READY, CLOSED }
    private Phase phase = Phase.CONNECT;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Ui ui;
    private final Set<String> hosts;
    private final OkHttpClient http;
    private final int hello = 1 + new SecureRandom().nextInt(255);
    private final WriteQueue writes;
    private final Runnable setupTimeout = () -> close("连接或握手超时，请检查板端中继窗口");
    private final Runnable requestTimeout = () -> abort(true, "请求已超时");
    private BluetoothGatt gatt;
    private BluetoothGattCharacteristic characteristic;
    private Wire.Get request;
    private Call call;

    BleSession(Ui ui, Set<String> hosts, OkHttpClient http) {
        this.ui = ui;
        this.hosts = new HashSet<>(hosts);
        this.http = http;
        writes = new WriteQueue(new WriteQueue.Timer() {
            public void after(Runnable task, long millis) { main.postDelayed(task, millis); }
            public void remove(Runnable task) { main.removeCallbacks(task); }
        }, () -> close("GATT 写入失败或超时，请重新连接"));
    }

    void connect(Context context, BluetoothDevice device) {
        if (device.getBondState() != BluetoothDevice.BOND_BONDED) { close("请先完成系统绑定"); return; }
        ui.update("正在连接已授权设备", false);
        gatt = device.connectGatt(context, false, this, BluetoothDevice.TRANSPORT_LE);
        if (gatt == null) { close("无法建立 GATT 连接"); return; }
        main.postDelayed(setupTimeout, 20000);
    }

    // Android 的蓝牙回调与网络线程均汇合到主线程。旧连接的回调按实例丢弃。
    private void event(BluetoothGatt from, Runnable next) {
        main.post(() -> {
            if (gatt != from || phase == Phase.CLOSED) return;
            try {
                if (from.getDevice().getBondState() != BluetoothDevice.BOND_BONDED) { close("系统绑定已失效"); return; }
                next.run();
            } catch (SecurityException e) { close("蓝牙权限已撤销"); }
        });
    }

    @Override public void onConnectionStateChange(BluetoothGatt from, int status, int state) {
        event(from, () -> {
            if (status != BluetoothGatt.GATT_SUCCESS || state == BluetoothProfile.STATE_DISCONNECTED) {
                close("设备已断开（" + status + "）"); return;
            }
            if (state == BluetoothProfile.STATE_CONNECTED && phase == Phase.CONNECT) {
                phase = Phase.DISCOVER;
                if (!from.discoverServices()) close("服务发现失败");
            }
        });
    }

    @Override public void onServicesDiscovered(BluetoothGatt from, int status) {
        event(from, () -> {
            if (phase != Phase.DISCOVER) return;
            BluetoothGattService service = from.getService(SERVICE);
            characteristic = service == null ? null : service.getCharacteristic(VALUE);
            int needed = BluetoothGattCharacteristic.PROPERTY_WRITE | BluetoothGattCharacteristic.PROPERTY_NOTIFY;
            if (status != BluetoothGatt.GATT_SUCCESS || characteristic == null || (characteristic.getProperties() & needed) != needed) {
                close("设备缺少 SZPI 上网伴侣特征"); return;
            }
            BluetoothGattDescriptor descriptor = characteristic.getDescriptor(CCCD);
            if (descriptor == null || !from.setCharacteristicNotification(characteristic, true)) { close("无法订阅板端通知"); return; }
            phase = Phase.SUBSCRIBE;
            writes.add(WriteQueue.Kind.CCCD, this, () -> {
                byte[] value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE;
                if (Build.VERSION.SDK_INT >= 33) return from.writeDescriptor(descriptor, value) == BluetoothStatusCodes.SUCCESS;
                return descriptor.setValue(value) && from.writeDescriptor(descriptor);
            }, null);
        });
    }

    @Override public void onDescriptorWrite(BluetoothGatt from, BluetoothGattDescriptor descriptor, int status) {
        event(from, () -> {
            if (phase != Phase.SUBSCRIBE || !CCCD.equals(descriptor.getUuid()) || descriptor.getCharacteristic() != characteristic) return;
            writes.completed(WriteQueue.Kind.CCCD, status == BluetoothGatt.GATT_SUCCESS);
            if (phase == Phase.CLOSED) return;
            phase = Phase.ACK;
            ui.update("已订阅，等待板端握手", false);
            send(Wire.control(Wire.HELLO, hello), this, null);
        });
    }

    private void send(byte[] value, Object owner, Runnable issued) {
        writes.add(WriteQueue.Kind.VALUE, owner, () -> {
            int mode = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT;
            if (Build.VERSION.SDK_INT >= 33) return gatt.writeCharacteristic(characteristic, value, mode) == BluetoothStatusCodes.SUCCESS;
            characteristic.setWriteType(mode);
            return characteristic.setValue(value) && gatt.writeCharacteristic(characteristic);
        }, issued);
    }

    @Override public void onCharacteristicWrite(BluetoothGatt from, BluetoothGattCharacteristic c, int status) {
        event(from, () -> { if (c == characteristic) writes.completed(WriteQueue.Kind.VALUE, status == BluetoothGatt.GATT_SUCCESS); });
    }

    @Override public void onCharacteristicChanged(BluetoothGatt from, BluetoothGattCharacteristic c, byte[] value) {
        notification(from, c, value);
    }
    @Override public void onCharacteristicChanged(BluetoothGatt from, BluetoothGattCharacteristic c) {
        if (Build.VERSION.SDK_INT < 33) notification(from, c, c.getValue());
    }
    private void notification(BluetoothGatt from, BluetoothGattCharacteristic c, byte[] value) {
        if (value == null) return;
        byte[] frame = value.clone();
        event(from, () -> { if (c == characteristic) receive(frame); });
    }

    private void receive(byte[] frame) {
        if (phase == Phase.ACK && Wire.isControl(frame, Wire.ACK, hello)) {
            phase = Phase.READY;
            main.removeCallbacks(setupTimeout);
            ui.update("会话已连接，等待板端请求", false);
            return;
        }
        if (phase != Phase.READY || frame.length < Wire.HEADER) return;
        int type = Wire.u(frame[0]), token = Wire.u(frame[1]);
        if (type == Wire.FAIL) {
            if (request != null && request.token == token && Wire.isControl(frame, Wire.FAIL, token)) abort(false, "板端已取消请求");
            return;
        }
        if (type == Wire.GET_BEGIN) {
            if (request != null) {
                if (request.token == token) abort(true, "重复的请求起始帧");
                else send(Wire.control(Wire.FAIL, token), this, null);
                return;
            }
            try {
                request = new Wire.Get(frame);
                main.postDelayed(requestTimeout, 12000);
            } catch (IllegalArgumentException e) { send(Wire.control(Wire.FAIL, token), this, null); }
            return;
        }
        if (request == null || request.token != token || (type != Wire.GET_DATA && type != Wire.GET_END)) return;
        try {
            String url = request.accept(frame);
            if (url != null) fetch(request, url);
        } catch (IllegalArgumentException e) { abort(true, "请求格式或目标域名未获允许"); }
    }

    private void fetch(Wire.Get owner, String url) {
        Call pending = RelayHttp.get(http, url, hosts);
        call = pending;
        ui.update("正在请求 " + pending.request().url().host(), false);
        pending.enqueue(new Callback() {
            @Override public void onFailure(Call failed, IOException e) {
                main.post(() -> { if (owner == request) abort(true, "HTTPS 请求失败或超时"); });
            }
            @Override public void onResponse(Call source, Response response) {
                try (Response result = response) {
                    byte[] body = RelayHttp.body(result);
                    main.post(() -> reply(owner, result.code(), body));
                } catch (IOException e) { onFailure(source, e); }
            }
        });
    }

    private void reply(Wire.Get owner, int status, byte[] body) {
        if (owner != request) return;
        call = null;
        main.removeCallbacks(requestTimeout);
        main.postDelayed(requestTimeout, 20000);
        for (byte[] frame : Wire.response(owner.token, status, body)) {
            // END 已提交时对端可能立刻送下一个 BEGIN，早于本机收到写完成回调。
            Runnable issued = Wire.u(frame[0]) != Wire.RESP_END ? null : () -> {
                main.removeCallbacks(requestTimeout);
                request = null;
                ui.update("HTTP " + status + " · " + body.length + " 字节", false);
            };
            send(frame, owner, issued);
        }
    }

    void cancelRequest() { if (request != null) abort(true, "已取消当前请求"); }
    private void abort(boolean report, String status) {
        if (request == null) return;
        Wire.Get owner = request;
        request = null;
        main.removeCallbacks(requestTimeout);
        if (call != null) { call.cancel(); call = null; }
        writes.discard(owner);
        if (report) send(Wire.control(Wire.FAIL, owner.token), this, null);
        if (phase != Phase.CLOSED) ui.update(status, false);
    }

    void close(String status) {
        if (phase == Phase.CLOSED) return;
        phase = Phase.CLOSED;
        writes.close();
        abort(false, status);
        main.removeCallbacks(setupTimeout);
        BluetoothGatt old = gatt;
        gatt = null;
        if (old != null) {
            try { old.disconnect(); } catch (SecurityException ignored) {}
            try { old.close(); } catch (SecurityException ignored) {}
        }
        ui.update(status, true);
    }
}
