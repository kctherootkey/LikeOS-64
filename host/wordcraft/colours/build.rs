// Copyright (C) 2026 The LikeOS Project

fn main() {
    let source = std::env::var("LIKEOS_THEME_RS").expect("LIKEOS_THEME_RS");
    let out = std::env::var("OUT_DIR").unwrap();
    std::fs::write(format!("{out}/theme.rs"), format!("#[path = {source:?}]\nmod likeos_theme;\n")).unwrap();
}
