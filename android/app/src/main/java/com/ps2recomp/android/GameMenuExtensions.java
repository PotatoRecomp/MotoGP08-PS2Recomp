package com.ps2recomp.android;

import android.content.Context;
import android.content.Intent;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.Uri;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.Collections;
import java.util.List;

public final class GameMenuExtensions {

    private static final String URL_HIKKI = "https://github.com/datfooldive";
    private static final String URL_POTATO = "https://github.com/PotatoRecomp";
    private static final String URL_DONATE = "https://sociabuzz.com/datfooldive/tribe";

    private GameMenuExtensions() {}

    public static List<SettingsMenu.ExtraTab> createTabs(SettingsMenu menu) {
        return Collections.singletonList(new CreditsTab());
    }

    // The SDK calls this at startup. Returning null means no splash screen.
    public static View createStartupSplash(GameActivity activity, Runnable onDone) {
        UpdateChecker.checkOnce(activity, info -> showUpdateNotice(activity, info));
        return null;
    }

    private static final class CreditsTab implements SettingsMenu.ExtraTab {
        @Override
        public String getTitle() {
            return "Credits";
        }

        @Override
        public String getTitle(SettingsMenu menu) {
            return menu.str(R.string.tab_credits);
        }

        @Override
        public MenuIcons.Icon getIcon() {
            return MenuIcons.Icon.HEART;
        }

        @Override
        public void sync() {}

        @Override
        public void buildContent(SettingsMenu menu) {
            menu.addSectionHeader(menu.str(R.string.tab_credits));
            menu.addActionRow("Hikki", "GITHUB", v -> openUrl(menu.getContext(), URL_HIKKI));
            menu.addActionRow("PotatoRecomp", "GITHUB", v -> openUrl(menu.getContext(), URL_POTATO));

            menu.addSectionHeader(menu.str(R.string.sec_support));
            LinearLayout row = menu.makeRow(menu.str(R.string.opt_support_dev));
            row.addView(menu.makeActionButton(menu.str(R.string.btn_donate), true,
                    v -> openUrl(menu.getContext(), URL_DONATE)),
                    new LinearLayout.LayoutParams(menu.dp(104), menu.dp(32)));
        }
    }

    private static void showUpdateNotice(GameActivity activity, UpdateChecker.Info info) {
        ViewGroup content = activity.findViewById(android.R.id.content);
        if (content == null) return;
        final float density = activity.getResources().getDisplayMetrics().density;

        LinearLayout card = new LinearLayout(activity);
        card.setOrientation(LinearLayout.HORIZONTAL);
        card.setGravity(Gravity.CENTER_VERTICAL);
        card.setBackground(box(SettingsMenu.BG_PANEL, SettingsMenu.ACCENT, density));
        card.setPadding(dp(12, density), dp(8, density), dp(10, density), dp(8, density));
        card.setClickable(true);

        LinearLayout texts = new LinearLayout(activity);
        texts.setOrientation(LinearLayout.VERTICAL);
        String title = UiLang.str(activity, R.string.update_available);
        if (!info.versionName.isEmpty()) title += " v" + info.versionName;
        texts.addView(text(activity, title, 12f, SettingsMenu.TEXT_PRIMARY, true));
        String note = UiLang.isIndonesian(activity) && !info.notesId.isEmpty() ? info.notesId : info.notesEn;
        if (!note.isEmpty()) {
            texts.addView(text(activity, note, 11.5f, SettingsMenu.TEXT_MUTED, false));
        }
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        tlp.rightMargin = dp(10, density);
        card.addView(texts, tlp);

        card.addView(button(activity, density, R.string.update_download, true, v -> {
            content.removeView(card);
            openUrl(activity, info.url);
        }), new LinearLayout.LayoutParams(dp(104, density), dp(30, density)));

        LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(dp(68, density), dp(30, density));
        llp.leftMargin = dp(6, density);
        card.addView(button(activity, density, R.string.update_later, false,
                v -> content.removeView(card)), llp);

        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                dp(460, density), ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        lp.topMargin = dp(12, density);
        content.addView(card, lp);
    }

    private static int dp(int value, float density) {
        return Math.round(value * density);
    }

    private static TextView button(GameActivity activity, float density, int label,
                                   boolean primary, View.OnClickListener onClick) {
        TextView btn = text(activity, UiLang.str(activity, label), 12f, SettingsMenu.TEXT_PRIMARY, true);
        btn.setGravity(Gravity.CENTER);
        btn.setIncludeFontPadding(false);
        StateListDrawable bg = new StateListDrawable();
        bg.addState(new int[]{android.R.attr.state_pressed},
                box(SettingsMenu.BTN_PRESSED, 0x55FFFFFF, density));
        bg.addState(new int[0], box(primary ? SettingsMenu.ACCENT : 0xB8121722,
                primary ? SettingsMenu.ACCENT : 0x38FFFFFF, density));
        btn.setBackground(bg);
        btn.setOnClickListener(onClick);
        return btn;
    }

    private static GradientDrawable box(int fill, int border, float density) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setStroke(Math.max(1, Math.round(density)), border);
        return d;
    }

    private static TextView text(GameActivity activity, String value, float sp, int color, boolean bold) {
        TextView t = new TextView(activity);
        t.setText(value);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    private static void openUrl(Context context, String url) {
        try {
            context.startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)));
        } catch (Throwable ignored) {}
    }
}
