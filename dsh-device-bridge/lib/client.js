/**
 * Browser half of dsh-device-bridge.
 *
 * This file is a hand-written DSH client bundle in the same
 * window.__ModuleLoader__ format emitted by the official client packages. It
 * watches which Session DSH currently shows in its main conversation view and
 * reports that selection to the Host half through the authenticated
 * /api/dsh-device-bridge/focus route. It deliberately has no UI of its own.
 */
window.__ModuleLoader__.load({
  id: "dsh-device-bridge",
  factory: (require) => {
    var module = { exports: {} };
    var exports = module.exports;
    Object.defineProperty(exports, Symbol.toStringTag, { value: "Module" });

    const inject = ["sessions", "layout"];

    function apply(ctx) {
      const list = ctx.sessions?.list;
      const panelInfo = ctx.layout?.panelInfo;
      if (!list || typeof list.getSnapshot !== "function" || typeof list.subscribe !== "function") return;

      const endpoint = (() => {
        try {
          return new URL("api/dsh-device-bridge/focus", document.baseURI).toString();
        } catch {
          return "/api/dsh-device-bridge/focus";
        }
      })();

      let disposed = false;
      let inFlight = false;
      let dirty = false;
      let timer = null;
      let acknowledged = undefined;
      let retryDelay = 1000;

      const currentFocus = () => {
        if (panelInfo && typeof panelInfo.getSnapshot === "function") {
          const info = panelInfo.getSnapshot();
          if (info && info.activePanelId !== null && info.activePanelId !== undefined) return null;
        }
        const snapshot = list.getSnapshot();
        const byId = snapshot && snapshot.byId;
        if (!byId || typeof byId !== "object") return null;
        for (const row of Object.values(byId)) {
          if (row && Number(row.retainedBy?.mainView ?? 0) > 0) {
            return typeof row.id === "string" && row.id.length > 0 ? row.id : null;
          }
        }
        return null;
      };

      const schedule = (delay) => {
        if (disposed) return;
        if (timer !== null) clearTimeout(timer);
        timer = setTimeout(() => {
          timer = null;
          void flush();
        }, delay);
      };

      async function flush() {
        if (disposed || inFlight) return;
        const value = currentFocus();
        if (value === acknowledged && !dirty) return;
        inFlight = true;
        dirty = false;
        try {
          const response = await fetch(endpoint, {
            method: "POST",
            credentials: "same-origin",
            headers: { "content-type": "application/json" },
            body: JSON.stringify({ sessionId: value }),
          });
          if (!response.ok) throw new Error("HTTP " + String(response.status));
          acknowledged = value;
          retryDelay = 1000;
          if (!disposed && (dirty || currentFocus() !== value)) schedule(50);
        } catch {
          if (!disposed) {
            schedule(retryDelay);
            retryDelay = Math.min(retryDelay * 2, 5000);
          }
        } finally {
          inFlight = false;
        }
      }

      const requestSync = () => {
        if (disposed) return;
        if (currentFocus() === acknowledged) return;
        if (inFlight) {
          dirty = true;
          return;
        }
        schedule(50);
      };

      ctx.effect(() => {
        const disposeSessions = list.subscribe(requestSync);
        const disposePanels = panelInfo && typeof panelInfo.subscribe === "function"
          ? panelInfo.subscribe(requestSync)
          : () => {};
        const onOnline = () => requestSync();
        if (typeof window !== "undefined" && typeof window.addEventListener === "function") {
          window.addEventListener("online", onOnline);
        }
        schedule(0);
        return () => {
          disposed = true;
          disposeSessions();
          disposePanels();
          if (timer !== null) {
            clearTimeout(timer);
            timer = null;
          }
          if (typeof window !== "undefined" && typeof window.removeEventListener === "function") {
            window.removeEventListener("online", onOnline);
          }
        };
      }, "dsh-device-bridge: focus tracking");
    }

    exports.inject = inject;
    exports.apply = apply;
    return module.exports;
  },
});
