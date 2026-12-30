package org.quest2linux.boot;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;

/** Two buttons around /data/q2linux/boot/start.sh, which does all the work as root. */
public class MainActivity extends Activity {
    private static final String SCRIPT = "sh /data/q2linux/boot/start.sh ";
    private TextView title, output;
    private ScrollView scroll;
    private Button start, check, last;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setPadding(48, 40, 48, 40);
        page.setBackgroundColor(Color.rgb(20, 26, 36));

        title = text(28);
        title.setText("SteamOS on this headset");
        page.addView(title);

        LinearLayout buttons = new LinearLayout(this);
        start = button("Start SteamOS", v -> confirm());
        check = button("Check", v -> run("check", "Checking"));
        last = button("Last log", v -> run("log", "Last start"));
        buttons.addView(start);
        buttons.addView(check);
        buttons.addView(last);
        page.addView(buttons);

        output = text(17);
        output.setTypeface(Typeface.MONOSPACE);
        output.setTextIsSelectable(true);
        scroll = new ScrollView(this);
        scroll.addView(output);
        page.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));
        setContentView(page);
        run("check", "Checking");
    }

    private TextView text(int size) {
        TextView t = new TextView(this);
        t.setTextSize(size);
        t.setTextColor(Color.WHITE);
        t.setPadding(0, 12, 0, 12);
        return t;
    }

    private Button button(String label, View.OnClickListener action) {
        Button b = new Button(this);
        b.setText(label);
        b.setTextSize(20);
        b.setAllCaps(false);
        b.setPadding(36, 24, 36, 24);
        b.setOnClickListener(action);
        return b;
    }

    private void confirm() {
        new AlertDialog.Builder(this)
                .setTitle("Start SteamOS?")
                .setMessage("Quest OS and all open apps will close.\n\nKeep the headset on. To leave SteamOS, hold the power button for 3 seconds, then turn the headset on again.")
                .setPositiveButton("Start", (d, w) -> launch())
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void busy(boolean on) {
        start.setEnabled(!on);
        check.setEnabled(!on);
        last.setEnabled(!on);
    }

    private void show(String heading, String body) {
        runOnUiThread(() -> {
            title.setText(heading);
            output.setText(body);
            scroll.post(() -> scroll.fullScroll(View.FOCUS_DOWN));
        });
    }

    private void run(String command, String heading) {
        busy(true);
        show(heading, "...");
        new Thread(() -> {
            String out = root(SCRIPT + command);
            String now = heading;
            if (command.equals("check")) now = out.contains("Ready to start") ? "Ready" : "Not ready";
            show(now, out);
            runOnUiThread(() -> busy(false));
        }).start();
    }

    private void launch() {
        busy(true);
        show("Starting SteamOS", "...");
        new Thread(() -> {
            String out = root(SCRIPT + "go");
            boolean stopped = out.contains("STOPPED");
            // the Quest interface, and this app with it, is closed shortly before the jump
            for (int i = 0; i < 120 && !stopped; i++) {
                try { Thread.sleep(1000); } catch (InterruptedException e) { return; }
                out = root(SCRIPT + "log");
                stopped = out.contains("STOPPED");
                show("Starting SteamOS", out);
            }
            show("SteamOS was not started", out);
            runOnUiThread(() -> busy(false));
        }).start();
    }

    /** Runs a command as root and returns everything it printed. */
    private static String root(String command) {
        try {
            Process p = new ProcessBuilder("su", "-c", command).redirectErrorStream(true).start();
            p.getOutputStream().close();
            ByteArrayOutputStream all = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            InputStream in = p.getInputStream();
            for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
            int code = p.waitFor();
            String out = all.toString("UTF-8").trim();
            if (out.isEmpty() && code != 0) return "Root access was refused (code " + code + ").";
            return out;
        } catch (Exception e) {
            return "No root access. Get root first, then press Check.\n\n" + e.getMessage();
        }
    }
}
