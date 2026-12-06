package org.szpi.companion;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.AlertDialog;
import android.bluetooth.*;
import android.bluetooth.le.*;
import android.content.*;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.os.*;
import android.text.InputType;
import android.view.View;
import android.view.ViewGroup;
import android.widget.*;

import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;
import okhttp3.OkHttpClient;

@SuppressLint("MissingPermission")
public final class MainActivity extends Activity {
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Map<String, BluetoothDevice> devices = new LinkedHashMap<>();
    private final OkHttpClient http = RelayHttp.client();
    private BluetoothAdapter adapter;
    private BluetoothLeScanner scanner;
    private ScanCallback scan;
    private BluetoothDevice selected;
    private Set<String> approved;
    private BleSession session;
    private boolean visible, receiverRegistered;
    private AlertDialog consent;
    private EditText domains;
    private Button scanButton, stopButton, cancelButton;
    private TextView status;
    private LinearLayout rows;
    private final Runnable scanLimit = () -> {
        stopScan();
        message(devices.isEmpty() ? "未发现设备，请检查板端广播" : "扫描结束，请选择设备");
    };
    private final Runnable bondLimit = () -> end("绑定超时，请重新选择设备");

    private final BroadcastReceiver bonds = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            BluetoothDevice peer = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
            if (!visible || selected == null || !selected.equals(peer) || !hasPermissions()) return;
            int state = selected.getBondState();
            if (state == BluetoothDevice.BOND_BONDED && session == null) beginSession();
            if (state == BluetoothDevice.BOND_NONE) end("绑定已取消或已解除");
        }
    };

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        BluetoothManager manager = getSystemService(BluetoothManager.class);
        adapter = manager == null ? null : manager.getAdapter();
        ScrollView scroll = new ScrollView(this);
        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        page.setPadding(pad, pad, pad, pad);
        // 目标 SDK 35 的边到边窗口需要让出系统栏。
        scroll.setOnApplyWindowInsetsListener((view, insets) -> {
            view.setPadding(insets.getSystemWindowInsetLeft(), insets.getSystemWindowInsetTop(),
                    insets.getSystemWindowInsetRight(), insets.getSystemWindowInsetBottom());
            return insets;
        });
        scroll.addView(page);
        setContentView(scroll);
        TextView title = label(page, "SZPI 上网伴侣", 24);
        title.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        status = label(page, "会话未连接", 16);
        label(page, "本次允许的公网域名", 16);
        domains = new EditText(this);
        domains.setSingleLine(false);
        domains.setMaxLines(4);
        domains.setHint("每行一个域名，例如 example.org");
        domains.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE
                | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        page.addView(domains);
        scanButton = button(page, "扫描附近设备", v -> scanOrRequest());
        cancelButton = button(page, "取消当前请求", v -> { if (session != null) session.cancelRequest(); });
        stopButton = button(page, "断开会话", v -> end("已断开会话"));
        rows = new LinearLayout(this);
        rows.setOrientation(LinearLayout.VERTICAL);
        page.addView(rows);
        controls();
    }

    private int dp(int n) { return (int) (getResources().getDisplayMetrics().density * n + 0.5f); }
    private TextView label(LinearLayout parent, String text, int size) {
        TextView view = new TextView(this);
        view.setText(text);
        view.setTextSize(size);
        view.setPadding(0, dp(8), 0, dp(4));
        parent.addView(view);
        return view;
    }
    private Button button(LinearLayout parent, String text, View.OnClickListener click) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setOnClickListener(click);
        parent.addView(b, ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        return b;
    }

    @Override protected void onStart() {
        super.onStart();
        visible = true;
        IntentFilter filter = new IntentFilter(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(bonds, filter, Context.RECEIVER_EXPORTED);
        else registerReceiver(bonds, filter);
        receiverRegistered = true;
    }
    @Override protected void onStop() {
        visible = false;
        if (consent != null) consent.dismiss();
        end("前台会话已结束");
        if (receiverRegistered) { unregisterReceiver(bonds); receiverRegistered = false; }
        super.onStop();
    }

    private String[] permissions() {
        if (Build.VERSION.SDK_INT >= 31) return new String[]{ Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT };
        return new String[]{ Manifest.permission.ACCESS_FINE_LOCATION };
    }
    private boolean hasPermissions() {
        for (String p : permissions()) if (checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) return false;
        return true;
    }
    private void scanOrRequest() {
        if (scan != null) { scanLimit.run(); return; }
        if (!hasPermissions()) { requestPermissions(permissions(), 1); return; }
        startScan();
    }
    @Override public void onRequestPermissionsResult(int code, String[] permissions, int[] grants) {
        super.onRequestPermissionsResult(code, permissions, grants);
        if (code == 1 && visible) {
            if (hasPermissions()) startScan();
            else message("缺少扫描或连接权限");
        }
    }

    private void startScan() {
        if (!visible || selected != null || scan != null) return;
        if (adapter == null || !adapter.isEnabled()) { message("请开启手机蓝牙"); return; }
        scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) { message("BLE 扫描不可用"); return; }
        devices.clear();
        rows.removeAllViews();
        scan = new ScanCallback() {
            @Override public void onScanResult(int type, ScanResult result) {
                if (scan != this || !visible || !hasPermissions()) return;
                BluetoothDevice device = result.getDevice();
                String address = device.getAddress();
                if (devices.containsKey(address) || devices.size() >= 100) return;
                devices.put(address, device);
                String name = result.getScanRecord() == null ? null : result.getScanRecord().getDeviceName();
                if (name == null) name = device.getName();
                String text = (name == null ? "未命名设备" : name) + "\n" + address;
                button(rows, text, v -> choose(device, text));
            }
            @Override public void onScanFailed(int error) {
                if (scan == this) { stopScan(); message("扫描失败（" + error + "）"); }
            }
        };
        try {
            scanner.startScan(null, new ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build(), scan);
            main.postDelayed(scanLimit, 12000);
            message("正在扫描附近设备");
            controls();
        } catch (RuntimeException e) { stopScan(); message("无法启动扫描，请检查蓝牙和权限"); }
    }
    private void stopScan() {
        main.removeCallbacks(scanLimit);
        ScanCallback old = scan;
        scan = null;
        if (old != null && scanner != null) {
            try { scanner.stopScan(old); } catch (RuntimeException ignored) {}
        }
        scanner = null;
        controls();
    }

    private void choose(BluetoothDevice device, String display) {
        if (!visible || selected != null) return;
        Set<String> hosts = new LinkedHashSet<>();
        try {
            for (String word : domains.getText().toString().trim().split("[,，\\s]+")) hosts.add(HostPolicy.name(word));
        } catch (IllegalArgumentException e) {
            domains.setError("请填写允许的完整公网域名");
            domains.requestFocus();
            return;
        }
        stopScan();
        consent = new AlertDialog.Builder(this).setTitle("授权本次前台会话")
                .setMessage(display + "\n\n允许此设备通过手机请求以下域名：\n" + String.join("\n", hosts))
                .setNegativeButton("取消", null)
                .setPositiveButton("同意并连接", (dialog, which) -> bind(device, hosts)).create();
        consent.setOnDismissListener(dialog -> consent = null);
        consent.show();
    }
    private void bind(BluetoothDevice device, Set<String> hosts) {
        if (!visible || selected != null || !hasPermissions()) return;
        selected = device;
        approved = hosts;
        rows.removeAllViews();
        controls();
        try {
            int state = device.getBondState();
            if (state == BluetoothDevice.BOND_BONDED) { beginSession(); return; }
            message("请在手机和板端确认绑定");
            if (state == BluetoothDevice.BOND_NONE && !device.createBond()) { end("无法启动系统绑定"); return; }
            main.postDelayed(bondLimit, 60000);
        } catch (SecurityException e) { end("缺少蓝牙连接权限"); }
    }
    private void beginSession() {
        main.removeCallbacks(bondLimit);
        if (!visible || session != null || selected == null) return;
        session = new BleSession((text, closed) -> {
            if (closed) { session = null; selected = null; approved = null; }
            message(text);
            controls();
        }, approved, http);
        try { session.connect(this, selected); }
        catch (RuntimeException e) { end("无法连接所选设备"); }
    }
    private void end(String text) {
        main.removeCallbacks(bondLimit);
        stopScan();
        if (session != null) session.close(text);
        selected = null;
        approved = null;
        devices.clear();
        rows.removeAllViews();
        message(text);
        controls();
    }
    private void controls() {
        boolean busy = selected != null;
        domains.setEnabled(!busy);
        scanButton.setEnabled(!busy);
        scanButton.setText(scan == null ? "扫描附近设备" : "结束扫描");
        stopButton.setVisibility(busy ? View.VISIBLE : View.GONE);
        cancelButton.setVisibility(session != null ? View.VISIBLE : View.GONE);
    }
    private void message(String text) { status.setText(text); }
}
