fn main() {
    #[cfg(target_os = "windows")]
    {
        // Match macOS/Linux 8 MB main-thread stack size on Windows MSVC so deep GPUI
        // layout/paint trees never hit Windows' tiny 1 MB default stack limit.
        if std::env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("msvc") {
            println!("cargo:rustc-link-arg-bin=NyanDesk=/STACK:8388608");
        }

        println!("cargo:rerun-if-changed=../../assets/nyandesk.ico");
        println!("cargo:rerun-if-changed=../../assets/app.manifest");
        let mut res = winresource::WindowsResource::new();
        res.set_icon("../../assets/nyandesk.ico");
        res.set_manifest_file("../../assets/app.manifest");
        res.compile()
            .expect("failed to compile Windows resource icon/manifest");
    }
}
