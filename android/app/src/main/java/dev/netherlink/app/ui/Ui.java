package dev.netherlink.app.ui;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

/**
 * 界面组件。只用平台控件（游戏进程会加载本应用的代码，不能引入 AndroidX），
 * 外观参照 Material 3：大圆角卡片、胶囊按钮、色调容器、清晰的层级与留白。
 */
public final class Ui {
    public enum ButtonStyle { FILLED, TONAL, OUTLINED, TEXT }

    public static final Typeface MEDIUM = Typeface.create("sans-serif-medium", Typeface.NORMAL);
    public static final Typeface REGULAR = Typeface.create("sans-serif", Typeface.NORMAL);

    public final Context context;
    public final Palette palette;

    public Ui(Context context, Palette palette) {
        this.context = context;
        this.palette = palette;
    }

    public int dp(float value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                context.getResources().getDisplayMetrics()));
    }

    // ---- 布局 ----------------------------------------------------------------

    public LinearLayout column() {
        LinearLayout layout = new LinearLayout(context);
        layout.setOrientation(LinearLayout.VERTICAL);
        return layout;
    }

    public LinearLayout row() {
        LinearLayout layout = new LinearLayout(context);
        layout.setOrientation(LinearLayout.HORIZONTAL);
        layout.setGravity(Gravity.CENTER_VERTICAL);
        return layout;
    }

    public static LinearLayout.LayoutParams wrap() {
        return new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    public static LinearLayout.LayoutParams fill() {
        return new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    public static LinearLayout.LayoutParams weight() {
        return new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
    }

    public LinearLayout.LayoutParams top(LinearLayout.LayoutParams params, float marginDp) {
        params.topMargin = dp(marginDp);
        return params;
    }

    public LinearLayout.LayoutParams start(LinearLayout.LayoutParams params, float marginDp) {
        params.setMarginStart(dp(marginDp));
        return params;
    }

    public View space(float heightDp) {
        View view = new View(context);
        view.setLayoutParams(new LinearLayout.LayoutParams(1, dp(heightDp)));
        return view;
    }

    public View divider() {
        View view = new View(context);
        view.setBackgroundColor(palette.outline);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(0.8f)));
        view.setLayoutParams(params);
        return view;
    }

    // ---- 文字 ----------------------------------------------------------------

    public TextView text(CharSequence value, float sp, int color, boolean medium) {
        TextView view = new TextView(context);
        view.setText(value);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color);
        view.setTypeface(medium ? MEDIUM : REGULAR);
        view.setIncludeFontPadding(false);
        view.setLineSpacing(0, 1.15f);
        return view;
    }

    public TextView display(CharSequence value) {
        return text(value, 28, palette.text, true);
    }

    public TextView title(CharSequence value) {
        return text(value, 17, palette.text, true);
    }

    public TextView body(CharSequence value) {
        return text(value, 15, palette.textSecondary, false);
    }

    public TextView caption(CharSequence value) {
        TextView view = text(value, 13, palette.textSecondary, false);
        view.setLineSpacing(0, 1.2f);
        return view;
    }

    public TextView label(CharSequence value) {
        TextView view = text(value, 13, palette.textSecondary, true);
        view.setLetterSpacing(0.02f);
        return view;
    }

    public static TextView singleLine(TextView view) {
        view.setSingleLine(true);
        view.setEllipsize(TextUtils.TruncateAt.END);
        return view;
    }

    // ---- 容器 ----------------------------------------------------------------

    public GradientDrawable rounded(int color, float radiusDp) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(color);
        drawable.setCornerRadius(dp(radiusDp));
        return drawable;
    }

    /** 卡片：圆角面 + 高度阴影 + 细描边。阴影由系统按卡片的圆角轮廓绘制。 */
    public LinearLayout card() {
        LinearLayout card = column();
        GradientDrawable background = rounded(palette.surface, 24);
        background.setStroke(Math.max(1, dp(0.75f)), palette.cardStroke);
        card.setBackground(background);
        card.setPadding(dp(20), dp(20), dp(20), dp(20));
        // 自己提供轮廓：GradientDrawable 带半透明描边时会把轮廓透明度报成 0，系统就不画阴影
        final float radius = dp(24);
        card.setOutlineProvider(new android.view.ViewOutlineProvider() {
            @Override
            public void getOutline(View view, android.graphics.Outline outline) {
                outline.setRoundRect(0, 0, view.getWidth(), view.getHeight(), radius);
                outline.setAlpha(1f);
            }
        });
        card.setElevation(dp(palette.dark ? 3 : 8));
        card.setOutlineAmbientShadowColor(palette.shadow);
        card.setOutlineSpotShadowColor(palette.shadow);
        card.addOnAttachStateChangeListener(SHADOW_UNCLIP);
        return card;
    }

    /**
     * 阴影画在卡片边界之外，由父容器绘制；任何一层父容器裁剪子视图（clipChildren 默认开启）都会把阴影按自己的边界切掉，
     * 看起来像被割开。卡片挂上视图树时，向上关闭裁剪，直到滚动容器（滚动容器必须裁剪，它的内容区留了边距）。
     */
    private static final View.OnAttachStateChangeListener SHADOW_UNCLIP = new View.OnAttachStateChangeListener() {
        @Override
        public void onViewAttachedToWindow(View view) {
            android.view.ViewParent parent = view.getParent();
            while (parent instanceof android.view.ViewGroup) {
                android.view.ViewGroup group = (android.view.ViewGroup) parent;
                if (group instanceof android.widget.ScrollView || group instanceof android.widget.HorizontalScrollView
                        || group.getId() == android.R.id.content) {
                    break;
                }
                group.setClipChildren(false);
                group.setClipToPadding(false);
                parent = group.getParent();
            }
        }

        @Override
        public void onViewDetachedFromWindow(View view) {}
    };

    /** 可点击时带水波纹的圆角背景。 */
    public Drawable pressable(int color, float radiusDp) {
        GradientDrawable mask = rounded(0xFFFFFFFF, radiusDp);
        Drawable content = color == 0 ? null : rounded(color, radiusDp);
        return new RippleDrawable(ColorStateList.valueOf(palette.ripple), content, mask);
    }

    // ---- 图标 ----------------------------------------------------------------

    public ImageView icon(int resource, float sizeDp, int color) {
        ImageView view = new ImageView(context);
        view.setImageResource(resource);
        view.setImageTintList(ColorStateList.valueOf(color));
        view.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return view;
    }

    /** 色调容器中的图标（卡片标题左侧）。 */
    public FrameLayout badge(int resource, int background, int foreground) {
        FrameLayout frame = new FrameLayout(context);
        frame.setBackground(rounded(background, 14));
        ImageView icon = new ImageView(context);
        icon.setImageResource(resource);
        icon.setImageTintList(ColorStateList.valueOf(foreground));
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(dp(24), dp(24), Gravity.CENTER);
        frame.addView(icon, params);
        frame.setLayoutParams(new LinearLayout.LayoutParams(dp(48), dp(48)));
        return frame;
    }

    public TextView pill(CharSequence value, int background, int foreground) {
        TextView view = text(value, 12, foreground, true);
        view.setBackground(rounded(background, 100));
        view.setPadding(dp(10), dp(5), dp(10), dp(5));
        view.setGravity(Gravity.CENTER);
        return view;
    }

    public View dot(int color, float sizeDp) {
        View view = new View(context);
        GradientDrawable drawable = new GradientDrawable();
        drawable.setShape(GradientDrawable.OVAL);
        drawable.setColor(color);
        view.setBackground(drawable);
        view.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return view;
    }

    public ProgressBar spinner(float sizeDp, int color) {
        ProgressBar bar = new ProgressBar(context);
        bar.setIndeterminate(true);
        bar.setIndeterminateTintList(ColorStateList.valueOf(color));
        bar.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return bar;
    }

    // ---- 按钮 ----------------------------------------------------------------

    public TextView button(CharSequence value, ButtonStyle style, View.OnClickListener onClick) {
        TextView view = text(value, 15, palette.accent, true);
        view.setGravity(Gravity.CENTER);
        view.setMinHeight(dp(48));
        view.setPadding(dp(22), 0, dp(22), 0);
        view.setClickable(true);
        view.setFocusable(true);
        view.setOnClickListener(onClick);
        switch (style) {
            case FILLED:
                view.setTextColor(palette.onAccent);
                view.setBackground(pressable(palette.accent, 100));
                break;
            case TONAL:
                view.setTextColor(palette.onAccentContainer);
                view.setBackground(pressable(palette.accentContainer, 100));
                break;
            case OUTLINED: {
                GradientDrawable border = rounded(0, 100);
                border.setStroke(dp(1), palette.outline);
                GradientDrawable mask = rounded(0xFFFFFFFF, 100);
                view.setBackground(new RippleDrawable(ColorStateList.valueOf(palette.ripple), border, mask));
                break;
            }
            case TEXT:
                view.setPadding(dp(14), 0, dp(14), 0);
                view.setBackground(pressable(0, 100));
                break;
        }
        return view;
    }

    public void setEnabled(TextView button, boolean enabled) {
        button.setEnabled(enabled);
        button.setAlpha(enabled ? 1f : 0.38f);
    }

    /** 圆形图标按钮（顶栏）。 */
    public FrameLayout iconButton(int resource, String description, View.OnClickListener onClick) {
        FrameLayout frame = new FrameLayout(context);
        frame.setBackground(pressable(0, 100));
        frame.setClickable(true);
        frame.setFocusable(true);
        frame.setContentDescription(description);
        frame.setOnClickListener(onClick);
        ImageView icon = new ImageView(context);
        icon.setImageResource(resource);
        icon.setImageTintList(ColorStateList.valueOf(palette.textSecondary));
        frame.addView(icon, new FrameLayout.LayoutParams(dp(24), dp(24), Gravity.CENTER));
        frame.setLayoutParams(new LinearLayout.LayoutParams(dp(48), dp(48)));
        return frame;
    }

    // ---- 分段选择 ------------------------------------------------------------

    /** 分段选择器：胶囊形底槽，选中项用色调容器高亮。onSelect 在点击未选中项时回调。 */
    public LinearLayout segmented(String[] options, int selected, java.util.function.IntConsumer onSelect) {
        LinearLayout track = row();
        track.setBackground(rounded(palette.surfaceHigh, 100));
        track.setPadding(dp(4), dp(4), dp(4), dp(4));
        for (int index = 0; index < options.length; index++) {
            final int option = index;
            boolean active = index == selected;
            TextView item = text(options[index], 14, active ? palette.onAccentContainer : palette.textSecondary, active);
            item.setGravity(Gravity.CENTER);
            item.setMinHeight(dp(40));
            item.setPadding(dp(8), 0, dp(8), 0);
            item.setBackground(active ? rounded(palette.accentContainer, 100) : pressable(0, 100));
            item.setClickable(true);
            item.setFocusable(true);
            item.setOnClickListener(v -> {
                if (option != selected && onSelect != null) {
                    onSelect.accept(option);
                }
            });
            track.addView(item, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        }
        return track;
    }

    // ---- 列表行 --------------------------------------------------------------

    /** 图标 + 标题/说明 + 末尾控件。onClick 非空时整行可点并显示箭头（trailing 为空时）。 */
    public LinearLayout listRow(int iconRes, int iconColor, CharSequence title, CharSequence subtitle, View trailing,
                                View.OnClickListener onClick) {
        LinearLayout row = row();
        row.setPadding(dp(4), dp(12), dp(4), dp(12));
        row.setMinimumHeight(dp(64));
        row.addView(icon(iconRes, 24, iconColor));
        LinearLayout texts = column();
        TextView titleView = text(title, 16, palette.text, false);
        texts.addView(titleView);
        if (subtitle != null && subtitle.length() > 0) {
            TextView sub = caption(subtitle);
            texts.addView(sub, top(fill(), 4));
        }
        row.addView(texts, start(weight(), 16));
        if (trailing != null) {
            row.addView(trailing, start(wrap(), 12));
        } else if (onClick != null) {
            ImageView chevron = icon(dev.netherlink.R.drawable.ic_chevron_right, 20, palette.textTertiary);
            LinearLayout.LayoutParams params = start(new LinearLayout.LayoutParams(dp(20), dp(20)), 8);
            row.addView(chevron, params);
        }
        if (onClick != null) {
            row.setBackground(pressable(0, 16));
            row.setClickable(true);
            row.setFocusable(true);
            row.setOnClickListener(onClick);
        }
        return row;
    }

    public static ColorDrawable solid(int color) {
        return new ColorDrawable(color);
    }
}
