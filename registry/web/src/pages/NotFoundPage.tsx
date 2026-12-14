import { Link } from "react-router-dom";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";

export function NotFoundPage() {
  return (
    <div className="mx-auto max-w-xl px-4 py-20 text-center sm:px-6">
      <Card accent className="p-10 space-y-4">
        <div className="font-mono text-xs uppercase tracking-widest text-clynx-cyan">404</div>
        <h1 className="font-display text-3xl font-bold text-text-primary">Page not found</h1>
        <p className="text-sm text-text-secondary">
          The registry route you requested does not exist.
        </p>
        <div className="flex justify-center gap-3 pt-2">
          <Link to="/">
            <Button>Go Home</Button>
          </Link>
          <Link to="/packages">
            <Button variant="secondary">Browse Packages</Button>
          </Link>
        </div>
      </Card>
    </div>
  );
}
