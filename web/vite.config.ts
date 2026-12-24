import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import tailwindcss from "@tailwindcss/vite";

// The PS3 client serves the package's USRDIR/web folder over HTTP with
// libmicrohttpd, using that folder as the "/" root context (see
// source/server/http_server.cpp). Assets are therefore referenced from the
// server root with a plain "/" base - no PS4-style "/app0/assets/" prefix.
export default defineConfig({
  base: "/",
  plugins: [react(), tailwindcss()],
  build: {
    // npm run build emits the hashed index.html / js / css into the package's
    // USRDIR/web folder, which becomes /dev_hdd0/game/RMTC00001/USRDIR/web on
    // the console; the HTTP server's "/" root context maps onto that folder.
    outDir: "../pkgfiles/USRDIR/web",
    // USRDIR/web also holds the images/favicon (copied in by hand, since vite
    // does not bundle them); they must survive the build.
    emptyOutDir: false,
    // Emit the hashed files directly into USRDIR/web (no nested assets/
    // folder), so the "/" base resolves straight to them.
    assetsDir: "",
    sourcemap: false,
  },
});
