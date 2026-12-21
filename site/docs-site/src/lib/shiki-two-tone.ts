// Code as on the landing (src/landing.css .tok-*), in the brand code shades, the one exception to orange only:
// keywords, numbers and literals orange, strings green, functions, types and JSON keys blue; comments and
// punctuation muted; everything else ink. Hex values because Shiki can't read CSS variables: the light theme's are
// --wd-<family>-code, --wd-ink and --wd-muted (each 4.5:1 or more on the panel). The dark theme matches the dark
// block in workerd.css and uses the families' mediums, which read on #1f1f1f.
type Kinds = { keyword: string; string: string; fn: string; literal: string };
const theme = (name: string, type: "light" | "dark", ink: string, muted: string, k: Kinds) => ({
  name,
  type,
  colors: { "editor.foreground": ink, "editor.background": "#00000000" },
  tokenColors: [
    { settings: { foreground: ink } },
    { scope: ["comment", "punctuation.definition.comment", "punctuation", "meta.brace"], settings: { foreground: muted } },
    { scope: ["keyword.control", "keyword.other", "keyword.declaration", "storage.type", "storage.modifier"], settings: { foreground: k.keyword } },
    { scope: ["string", "punctuation.definition.string"], settings: { foreground: k.string } },
    { scope: ["entity.name.function", "support.function", "entity.name.type", "entity.name.class", "support.class", "support.type", "support.type.property-name"], settings: { foreground: k.fn } },
    { scope: ["constant.numeric", "constant.language", "constant.character"], settings: { foreground: k.literal } },
  ],
});

export const twoTone = {
  light: theme("workerd-light", "light", "#1f1f1f", "#5c5c5c", { keyword: "#b34f29", string: "#1f7e48", fn: "#2268e1", literal: "#b34f29" }),
  dark: theme("workerd-dark", "dark", "#ffffff", "#c2c2c2", { keyword: "#fea700", string: "#80d328", fn: "#38c5f6", literal: "#fea700" }),
};
