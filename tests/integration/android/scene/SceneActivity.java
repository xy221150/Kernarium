// SPDX-License-Identifier: Apache-2.0
package org.example.andarium.scene;

import android.app.Activity;
import android.os.Bundle;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

public final class SceneActivity extends Activity implements SurfaceHolder.Callback {
    static {
        System.loadLibrary("scene");
    }

    private static native void render(Surface surface, boolean vulkan, String token, int windows);
    private static native void cancel();
    private boolean started;

    @Override
    public void onCreate(Bundle bundle) {
        super.onCreate(bundle);
        SurfaceView view = new SurfaceView(this);
        view.setKeepScreenOn(true);
        view.getHolder().addCallback(this);
        setContentView(view);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {}

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        String token = getIntent().getStringExtra("token");
        String api = getIntent().getStringExtra("api");
        int windows = getIntent().getIntExtra("windows", 1);
        if (started) {
            return;
        }
        if (windows < 1 || windows > 60 || token == null || !token.matches("[0-9a-f]{16}")
                || !("vulkan".equals(api) || "gles".equals(api))) {
            finish();
            return;
        }
        started = true;
        Surface surface = holder.getSurface();
        new Thread(() -> render(surface, "vulkan".equals(api), token, windows), "scene").start();
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        cancel();
    }
}
