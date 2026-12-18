package com.kbd.ime;

import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.view.MotionEvent;
import android.view.View;

import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Android 适配层：Canvas 渲染 + 触摸转发。
 * 不含任何业务规则；几何、手势、状态分别由 KbdLayout / KbdGestures / KbdApp 负责。
 */
final class KbdInputView extends View implements KbdRenderer.Sink, KbdGestures.Timer {

    private final KbdApp app;
    private final KbdRenderer renderer = new KbdRenderer();
    private final Handler handler = new Handler(Looper.getMainLooper());

    private final Paint rectPaint = new Paint();
    // Unifont 是点阵字体：关闭抗锯齿，16px 整数倍下保持 1-bit 锐利。
    private final Paint textPaint = new Paint();
    private final LinkedHashMap<Integer, Paint.FontMetrics> metricsCache =
            new LinkedHashMap<>();
    private final LinkedHashMap<String, Bitmap> textCache =
            new LinkedHashMap<>(64, 0.75f, true) {
                @Override
                protected boolean removeEldestEntry(Map.Entry<String, Bitmap> eldest) {
                    return size() > TEXT_CACHE_MAX;
                }
            };
    private Typeface typeface = Typeface.MONOSPACE;

    private static final int TEXT_CACHE_MAX = 256;
    private static final int TEXT_CACHE_MAX_LEN = 4;

    private KbdLayout layout;
    private KbdGestures gestures;
    private Canvas canvasRef;
    private boolean dirty = true;
    private int availableHeight;
    /** 每个设备/方向只算一次；旋转回来直接复用。 */
    private static final int LAYOUT_CACHE_MAX = 4;
    private final LinkedHashMap<String, KbdLayout> layoutCache =
            new LinkedHashMap<>(4, 0.75f, true);

    private final Runnable longPressRun = new Runnable() {
        @Override
        public void run() {
            gestures.longPressDue();
            invalidateActive();
        }
    };

    private final Runnable repeatRun = new Runnable() {
        @Override
        public void run() {
            gestures.repeatDue();
            invalidateActive();
            handler.postDelayed(this, KbdGestures.REPEAT_MS);
        }
    };

    KbdInputView(Context context, KbdApp app) {
        super(context);
        this.app = app;
        typeface = KbdUi.unifont(context);
        textPaint.setTypeface(typeface);
        setFocusable(true);
        setClickable(true);
        applyPalette();
    }

    private void applyPalette() {
        renderer.setDark(KbdUi.isNight(getContext()));
    }

    @Override
    protected void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        applyPalette();
        refreshLayout();
    }

    /** 窗口尺寸/安全区变化：下次测量重建布局。 */
    void refreshLayout() {
        dirty = true;
        requestLayout();
        invalidate();
    }

    private int widthHint(int spec) {
        int w = MeasureSpec.getSize(spec);
        return w > 0 ? w : getResources().getDisplayMetrics().widthPixels;
    }

    /**
     * 模式/F 级按屏幕高度算。IME 窗口在首次测量后可能被压到键盘高度，
     * 不能把 MeasureSpec 的当前高度当成屏幕高，否则会越测越小。
     */
    private int heightHint(int spec) {
        int screen = getResources().getDisplayMetrics().heightPixels;
        return Math.max(screen, MeasureSpec.getSize(spec));
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int width = widthHint(widthMeasureSpec);
        availableHeight = heightHint(heightMeasureSpec);
        rebuild(width, availableHeight);
        setMeasuredDimension(width, layout.totalH);
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        rebuild(w, availableHeight > 0 ? availableHeight
                : getResources().getDisplayMetrics().heightPixels);
    }

    private void rebuild(int width, int height) {
        int b = app.bottomSafe();
        if (layout != null && layout.width == width
                && layout.height == height && layout.b == b) {
            dirty = false;
            return;
        }
        String key = width + "x" + height + "@" + b;
        KbdLayout cached = layoutCache.get(key);
        if (cached == null) {
            cached = new KbdLayout(width, height, b);
            layoutCache.put(key, cached);
            if (layoutCache.size() > LAYOUT_CACHE_MAX) {
                Iterator<String> it = layoutCache.keySet().iterator();
                if (it.hasNext()) {
                    it.next();
                    it.remove();
                }
            }
        }
        layout = cached;
        gestures = new KbdGestures(layout, app, this);
        app.setLayout(layout);
        app.setLandscape(layout.landscape);
        dirty = false;
    }

    KbdLayout layout() {
        return layout;
    }

    // ---------- 绘制 ----------

    @Override
    protected void onDraw(Canvas canvas) {
        if (layout == null) {
            return;
        }
        canvasRef = canvas;
        renderer.setDark(app.isDark(KbdUi.isNight(getContext())));
        renderer.render(this, layout, app, gestures.pressed());
        canvasRef = null;
    }

    @Override
    public void fillRect(float l, float t, float r, float b, int argb) {
        if (canvasRef == null) {
            return;
        }
        rectPaint.setColor(argb);
        rectPaint.setStyle(Paint.Style.FILL);
        canvasRef.drawRect(l, t, r, b, rectPaint);
    }

    @Override
    public void text(String text, float cx, float cy, float size, int argb,
                     boolean centered, float maxWidth) {
        if (canvasRef == null || text == null || text.isEmpty()) {
            return;
        }
        int fontSize = Math.round(size);
        String label = ellipsize(text, fontSize, maxWidth);
        if (label.isEmpty()) {
            return;
        }
        if (label.length() <= TEXT_CACHE_MAX_LEN) {
            Bitmap bmp = textBitmap(label, fontSize, argb);
            if (bmp != null) {
                Paint.FontMetrics fm = metrics(fontSize);
                float left = centered ? cx - bmp.getWidth() / 2f : cx;
                float top = cy - (fm.ascent + fm.descent) / 2f + fm.ascent;
                canvasRef.drawBitmap(bmp, Math.round(left), Math.round(top), null);
                return;
            }
        }
        textPaint.setTextSize(size);
        textPaint.setColor(argb);
        textPaint.setTextAlign(centered ? Paint.Align.CENTER : Paint.Align.LEFT);
        Paint.FontMetrics fm = metrics(fontSize);
        canvasRef.drawText(label, cx, cy - (fm.ascent + fm.descent) / 2f, textPaint);
    }

    /** 短标签按 (文本, 字号, 颜色) 缓存成小位图，避免每帧重复排版与栅格化。 */
    private Bitmap textBitmap(String label, int size, int argb) {
        String key = label + '\u0000' + size + '\u0000' + argb;
        Bitmap cached = textCache.get(key);
        if (cached != null) {
            return cached;
        }
        int width = KbdLayout.textWidth(label, size);
        if (width <= 0) {
            return null;
        }
        Paint.FontMetrics fm = metrics(size);
        int height = Math.max(1, (int) Math.ceil(fm.descent - fm.ascent) + 1);
        Bitmap bmp;
        try {
            bmp = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        } catch (Throwable t) {
            return null;
        }
        Canvas c = new Canvas(bmp);
        textPaint.setTextSize(size);
        textPaint.setColor(argb);
        textPaint.setTextAlign(Paint.Align.LEFT);
        c.drawText(label, 0, -fm.ascent, textPaint);
        textCache.put(key, bmp);
        return bmp;
    }

    private Paint.FontMetrics metrics(int size) {
        Paint.FontMetrics fm = metricsCache.get(size);
        if (fm == null) {
            textPaint.setTextSize(size);
            fm = textPaint.getFontMetrics();
            metricsCache.put(size, fm);
        }
        return fm;
    }

    /** Unifont 确定性字宽（全角 size、半角 size/2），不再逐字符 measureText。 */
    private String ellipsize(String text, int size, float maxWidth) {
        if (maxWidth <= 0) {
            return text;
        }
        int max = (int) Math.floor(maxWidth);
        int width = KbdLayout.textWidth(text, size);
        if (width <= max) {
            return text;
        }
        String ellipsis = "…";
        int avail = max - KbdLayout.textWidth(ellipsis, size);
        int end = text.length();
        while (end > 0 && width > avail) {
            char ch = text.charAt(end - 1);
            width -= KbdLayout.fullWidth(ch) ? size : size / 2;
            end--;
        }
        return text.substring(0, end) + ellipsis;
    }

    // ---------- 触摸 ----------

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (gestures == null) {
            return false;
        }
        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                if (!gestures.down(event.getX(), event.getY())) {
                    return false;
                }
                invalidateActive();
                return true;
            case MotionEvent.ACTION_MOVE:
                gestures.move(event.getY());
                invalidateActive();
                return true;
            case MotionEvent.ACTION_UP: {
                float[] rect = gestures.activeRect();
                gestures.up(event.getX(), event.getY());
                invalidateRect(rect);
                return true;
            }
            case MotionEvent.ACTION_CANCEL: {
                float[] rect = gestures.activeRect();
                gestures.cancel();
                invalidateRect(rect);
                return true;
            }
            default:
                return true;
        }
    }

    /** 按下/滑动只影响当前按键，只重绘该矩形。 */
    private void invalidateActive() {
        invalidateRect(gestures == null ? null : gestures.activeRect());
    }

    private void invalidateRect(float[] r) {
        if (r == null) {
            invalidate();
            return;
        }
        int l = Math.max(0, (int) Math.floor(r[0]) - 1);
        int t = Math.max(0, (int) Math.floor(r[1]) - 1);
        int rr = Math.min(getWidth(), (int) Math.ceil(r[2]) + 1);
        int bb = Math.min(getHeight(), (int) Math.ceil(r[3]) + 1);
        if (rr > l && bb > t) {
            invalidate(l, t, rr, bb);
        } else {
            invalidate();
        }
    }

    // ---------- KbdGestures.Timer ----------

    @Override
    public void armLongPress() {
        handler.postDelayed(longPressRun, KbdGestures.LONG_PRESS_MS);
    }

    @Override
    public void armRepeat() {
        handler.postDelayed(repeatRun, KbdGestures.REPEAT_MS);
    }

    @Override
    public void cancel() {
        handler.removeCallbacks(longPressRun);
        handler.removeCallbacks(repeatRun);
    }
}
