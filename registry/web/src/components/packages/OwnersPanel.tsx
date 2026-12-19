import { useState } from "react";
import type { FormEvent } from "react";
import {
  useAddOwner,
  useCreatePackageInvitation,
  usePackageInvitations,
  useRemoveOwner,
  useTransferPackageOwnership,
} from "../../api/hooks.ts";
import { useToast } from "../../context/ToastContext.tsx";
import { formatDate } from "../../lib/format.ts";
import { Badge } from "../ui/Badge.tsx";
import { Button } from "../ui/Button.tsx";
import { PlusIcon, TrashIcon } from "../ui/Icons.tsx";
import { Modal } from "../ui/Modal.tsx";

interface OwnersPanelProps {
  packageName: string;
  owners: string[];
  canManage: boolean;
}

export function OwnersPanel({ packageName, owners, canManage }: OwnersPanelProps) {
  const [loginInput, setLoginInput] = useState("");
  const [inviteInput, setInviteInput] = useState("");
  const [transferInput, setTransferInput] = useState("");
  const [transferConfirmTarget, setTransferConfirmTarget] = useState<string | null>(null);

  const addOwner = useAddOwner(packageName);
  const removeOwner = useRemoveOwner(packageName);
  const invitationsQuery = usePackageInvitations(packageName, canManage);
  const createInvitation = useCreatePackageInvitation(packageName);
  const transferOwnership = useTransferPackageOwnership(packageName);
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

  function handleInvite(event: FormEvent) {
    event.preventDefault();
    const cleaned = inviteInput.trim().replace(/^@/, "");
    if (!cleaned) {
      return;
    }
    createInvitation.mutate(cleaned, {
      onSuccess: (res) => {
        setInviteInput("");
        pushToast("Invitation sent", "success", `@${res.invitee_github_login}`);
      },
      onError: (err) => {
        pushToast("Could not send invitation", "error", err.message);
      },
    });
  }

  function handleOpenTransfer(event: FormEvent) {
    event.preventDefault();
    const cleaned = transferInput.trim().replace(/^@/, "");
    if (!cleaned) {
      return;
    }
    setTransferConfirmTarget(cleaned);
  }

  function handleConfirmTransfer() {
    if (!transferConfirmTarget) {
      return;
    }
    transferOwnership.mutate(transferConfirmTarget, {
      onSuccess: (res) => {
        pushToast("Ownership transferred", "success", `@${res.transferred_to}`);
        setTransferInput("");
        setTransferConfirmTarget(null);
      },
      onError: (err) => {
        pushToast("Transfer failed", "error", err.message);
      },
    });
  }

  const invitations = invitationsQuery.data?.invitations ?? [];

  return (
    <div className="space-y-4">
      <div className="space-y-2">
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

        {canManage && owners.length === 1 ? (
          <p className="text-xs text-text-muted">
            Last-owner protection: the final owner cannot be removed directly. Add another owner or
            transfer ownership below.
          </p>
        ) : null}
      </div>

      {canManage ? (
        <div className="space-y-4">
          <form onSubmit={handleAdd} className="flex gap-2">
            <input
              type="text"
              value={loginInput}
              onChange={(event) => setLoginInput(event.target.value)}
              placeholder="github-handle"
              aria-label="GitHub handle to add as owner"
              className="min-w-0 flex-1 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-mono text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none"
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

          {/* Invite Owner + Pending Invitations */}
          <div className="border-t border-border-subtle pt-3 space-y-2.5">
            <h3 className="text-xs font-semibold uppercase tracking-wider text-text-muted">
              Invite Owner
            </h3>
            <form onSubmit={handleInvite} className="flex gap-2">
              <input
                type="text"
                value={inviteInput}
                onChange={(event) => setInviteInput(event.target.value)}
                placeholder="invite-github-login"
                aria-label="GitHub login to invite as owner"
                className="min-w-0 flex-1 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-mono text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none"
              />
              <Button
                type="submit"
                variant="secondary"
                size="sm"
                disabled={createInvitation.isPending || !inviteInput.trim()}
              >
                <span>{createInvitation.isPending ? "Inviting..." : "Invite"}</span>
              </Button>
            </form>

            {invitationsQuery.isLoading ? (
              <p className="text-xs text-text-muted">Loading pending invitations...</p>
            ) : invitationsQuery.isError ? (
              <p className="text-xs text-text-muted">Pending invitations unavailable.</p>
            ) : invitations.length > 0 ? (
              <ul className="space-y-1.5" aria-label="Pending owner invitations">
                {invitations.map((inv) => {
                  const status = inv.revoked_at
                    ? "revoked"
                    : inv.accepted_at
                      ? "accepted"
                      : "pending";
                  return (
                    <li
                      key={String(inv.id ?? inv.invitee_github_login)}
                      className="flex flex-wrap items-center justify-between gap-2 rounded-lg border border-border-subtle bg-surface px-2.5 py-1.5 text-xs"
                    >
                      <span className="font-mono text-text-primary">@{inv.invitee_github_login}</span>
                      <div className="flex items-center gap-1.5">
                        <Badge tone={status === "revoked" ? "yanked" : status === "accepted" ? "stable" : "neutral"}>
                          {status}
                        </Badge>
                        {inv.created_at ? (
                          <span className="text-[11px] text-text-muted">
                            {formatDate(inv.created_at)}
                          </span>
                        ) : null}
                      </div>
                    </li>
                  );
                })}
              </ul>
            ) : (
              <p className="text-xs text-text-muted">No pending invitations.</p>
            )}
          </div>

          {/* Transfer Ownership */}
          <div className="border-t border-border-subtle pt-3 space-y-2">
            <h3 className="text-xs font-semibold uppercase tracking-wider text-text-muted">
              Transfer Ownership
            </h3>
            <p className="text-xs text-text-muted">
              Hand off primary ownership of <code className="font-mono">{packageName}</code> to
              another GitHub account. Last-owner protection prevents orphan packages.
            </p>
            <form onSubmit={handleOpenTransfer} className="flex gap-2">
              <input
                type="text"
                value={transferInput}
                onChange={(event) => setTransferInput(event.target.value)}
                placeholder="new-owner-login"
                aria-label="GitHub login to transfer ownership to"
                className="min-w-0 flex-1 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-mono text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none"
              />
              <Button
                type="submit"
                variant="danger"
                size="sm"
                disabled={transferOwnership.isPending || !transferInput.trim()}
              >
                Transfer
              </Button>
            </form>
          </div>

          <Modal
            open={transferConfirmTarget !== null}
            onClose={() => setTransferConfirmTarget(null)}
            title={`Transfer ownership of ${packageName}?`}
            description={`Ownership will be transferred to @${transferConfirmTarget ?? ""}. Confirm before proceeding; packages are protected from losing their last owner.`}
          >
            <div className="space-y-4">
              <p className="text-xs text-text-secondary rounded-lg border border-amber-500/40 bg-amber-500/10 p-3">
                This action changes package control. Make sure{" "}
                <code className="font-mono font-semibold">@{transferConfirmTarget}</code> is the
                intended recipient.
              </p>
              <div className="flex justify-end gap-2">
                <Button variant="ghost" onClick={() => setTransferConfirmTarget(null)}>
                  Cancel
                </Button>
                <Button
                  variant="danger"
                  disabled={transferOwnership.isPending}
                  onClick={handleConfirmTransfer}
                >
                  {transferOwnership.isPending ? "Transferring..." : "Confirm Transfer"}
                </Button>
              </div>
            </div>
          </Modal>
        </div>
      ) : null}
    </div>
  );
}
