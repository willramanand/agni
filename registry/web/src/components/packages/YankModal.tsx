import { useEffect, useState } from "react";
import type { FormEvent } from "react";
import { Button } from "../ui/Button.tsx";
import { Input } from "../ui/Input.tsx";
import { Modal } from "../ui/Modal.tsx";

interface YankModalProps {
  open: boolean;
  packageName: string;
  version: string;
  currentlyYanked: boolean;
  isSubmitting: boolean;
  onClose: () => void;
  onConfirm: (reason: string) => void;
}

export function YankModal({
  open,
  packageName,
  version,
  currentlyYanked,
  isSubmitting,
  onClose,
  onConfirm,
}: YankModalProps) {
  const [reason, setReason] = useState("");

  useEffect(() => {
    if (open) {
      setReason("");
    }
  }, [open, version]);

  function handleSubmit(event: FormEvent) {
    event.preventDefault();
    onConfirm(reason.trim());
  }

  return (
    <Modal
      open={open}
      onClose={onClose}
      title={currentlyYanked ? `Unyank ${packageName}@${version}` : `Yank ${packageName}@${version}`}
      description={
        currentlyYanked
          ? "Restore this version so new `clynx add` resolutions can pick it again."
          : "Yanked versions remain in existing lockfiles, but new dependency resolutions will skip them."
      }
    >
      <form onSubmit={handleSubmit} className="space-y-4">
        {!currentlyYanked ? (
          <Input
            id="yank-reason"
            label="Reason (optional)"
            value={reason}
            onChange={(event) => setReason(event.target.value)}
            placeholder="e.g. Superseded by 1.0.1 security patch"
            maxLength={240}
          />
        ) : null}

        <div className="flex justify-end gap-2 pt-2">
          <Button variant="ghost" onClick={onClose} disabled={isSubmitting}>
            Cancel
          </Button>
          <Button
            type="submit"
            variant={currentlyYanked ? "primary" : "danger"}
            disabled={isSubmitting}
          >
            {isSubmitting
              ? "Saving..."
              : currentlyYanked
                ? "Confirm Unyank"
                : "Confirm Yank"}
          </Button>
        </div>
      </form>
    </Modal>
  );
}
