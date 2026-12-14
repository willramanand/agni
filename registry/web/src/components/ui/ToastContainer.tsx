import { useToast } from "../../context/ToastContext.tsx";
import { CloseIcon } from "./Icons.tsx";

export function ToastContainer() {
  const { toasts, dismissToast } = useToast();

  if (toasts.length === 0) {
    return null;
  }

  return (
    <div
      className="fixed bottom-4 right-4 z-50 flex w-full max-w-sm flex-col gap-2 pointer-events-none"
      aria-live="polite"
    >
      {toasts.map((toast) => {
        const toneBorder =
          toast.tone === "success"
            ? "border-emerald-500/40"
            : toast.tone === "error"
              ? "border-red-500/40"
              : "border-clynx-violet/40";
        return (
          <div
            key={toast.id}
            className={`pointer-events-auto rounded-xl border ${toneBorder} bg-surface-elevated p-3.5 shadow-xl backdrop-blur-md flex items-start justify-between gap-3`}
          >
            <div className="min-w-0">
              <div className="text-sm font-semibold text-text-primary">{toast.title}</div>
              {toast.description ? (
                <div className="mt-0.5 truncate text-xs font-mono text-text-secondary">
                  {toast.description}
                </div>
              ) : null}
            </div>
            <button
              type="button"
              onClick={() => dismissToast(toast.id)}
              aria-label="Dismiss notification"
              className="rounded p-1 text-text-muted hover:text-text-primary"
            >
              <CloseIcon className="h-3.5 w-3.5" />
            </button>
          </div>
        );
      })}
    </div>
  );
}
