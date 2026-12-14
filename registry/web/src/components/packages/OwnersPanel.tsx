import { useState } from "react";
import type { FormEvent } from "react";
import { useAddOwner, useRemoveOwner } from "../../api/hooks.ts";
import { useToast } from "../../context/ToastContext.tsx";
import { Badge } from "../ui/Badge.tsx";
import { Button } from "../ui/Button.tsx";
import { PlusIcon, TrashIcon } from "../ui/Icons.tsx";

interface OwnersPanelProps {
  packageName: string;
  owners: string[];
  canManage: boolean;
}

export function OwnersPanel({ packageName, owners, canManage }: OwnersPanelProps) {
  const [loginInput, setLoginInput] = useState("");
  const addOwner = useAddOwner(packageName);
  const removeOwner = useRemoveOwner(packageName);
  const { pushToast } = useToast();

  function handleAdd(event: FormEvent) {
    event.preventDefault();
    const cleaned = loginInput.trim().replace(/^@/, "");
    if (!cleaned) {
      return;
    }
    addOwner.mutate(cleaned, {
      onSuccess: (res) => {
        setLoginInput("");
        pushToast("Owner added", "success", `@${res.added}`);
      },
      onError: (err) => {
        pushToast("Could not add owner", "error", err.message);
      },
    });
  }

  function handleRemove(login: string) {
    removeOwner.mutate(login, {
      onSuccess: (res) => {
        pushToast("Owner removed", "info", `@${res.removed}`);
      },
      onError: (err) => {
        pushToast("Could not remove owner", "error", err.message);
      },
    });
  }

  return (
    <div className="space-y-3">
      <div className="flex flex-wrap gap-2">
        {owners.length === 0 ? (
          <span className="text-sm text-text-muted">No owners listed.</span>
        ) : (
          owners.map((owner) => (
            <div
              key={owner}
              className="inline-flex items-center gap-1.5 rounded-full border border-border-subtle bg-surface px-2.5 py-1"
            >
              <Badge tone="neutral" className="border-0 bg-transparent px-0 py-0 font-mono">
                @{owner}
              </Badge>
              {canManage && owners.length > 1 ? (
                <button
                  type="button"
                  onClick={() => handleRemove(owner)}
                  disabled={removeOwner.isPending}
                  aria-label={`Remove owner ${owner}`}
                  title={`Remove @${owner}`}
                  className="rounded-full p-0.5 text-text-muted hover:text-red-500 transition"
                >
                  <TrashIcon className="h-3.5 w-3.5" />
                </button>
              ) : null}
            </div>
          ))
        )}
      </div>

      {canManage ? (
        <form onSubmit={handleAdd} className="flex gap-2 pt-1">
          <input
            type="text"
            value={loginInput}
            onChange={(event) => setLoginInput(event.target.value)}
            placeholder="github-handle"
            aria-label="GitHub handle to add as owner"
            className="min-w-0 flex-1 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-mono text-text-primary placeholder:text-text-muted focus:border-clynx-violet focus:outline-none"
          />
          <Button
            type="submit"
            variant="secondary"
            size="sm"
            disabled={addOwner.isPending || !loginInput.trim()}
          >
            <PlusIcon className="h-3.5 w-3.5" />
            <span>{addOwner.isPending ? "Adding..." : "Add"}</span>
          </Button>
        </form>
      ) : null}
    </div>
  );
}
