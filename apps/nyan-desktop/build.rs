fn main() {
    #[cfg(target_os = "windows")]
    {
        println!("cargo:rerun-if-changed=../../assets/nyandesk.ico");
        println!("cargo:rerun-if-changed=../../assets/app.manifest");
        let mut res = winresource::WindowsResource::new();
        res.set_icon("../../assets/nyandesk.ico");
        res.set_manifest_file("../../assets/app.manifest");
        res.compile()
            .expect("failed to compile Windows resource icon/manifest");
    }
}
