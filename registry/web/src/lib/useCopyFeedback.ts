import { useEffect, useState } from "react";

export function useCopyFeedback<T>(initial: T, delay: number) {
  const [copy, setCopy] = useState<{ value: T } | null>(null);
  useEffect(() => {
    if (copy === null) return;
    const reset = window.setTimeout(() => setCopy(null), delay);
    return () => window.clearTimeout(reset);
  }, [copy, delay]);
  return [copy === null ? initial : copy.value, (value: T) => setCopy({ value })] as const;
}
