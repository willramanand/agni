import { Component } from "react";
import type { ErrorInfo, ReactNode } from "react";
import { AlertTriangleIcon } from "./Icons.tsx";

interface ErrorBoundaryState {
  hasError: boolean;
  message: string;
}

export class ErrorBoundary extends Component<{ children: ReactNode }, ErrorBoundaryState> {
  state: ErrorBoundaryState = { hasError: false, message: "" };

  static getDerivedStateFromError(error: Error): ErrorBoundaryState {
    return { hasError: true, message: error.message || "Unexpected rendering error" };
  }

  componentDidCatch(_error: Error, _info: ErrorInfo) {
    // Error boundary captured unexpected render failure.
  }

  render() {
    if (this.state.hasError) {
      return (
        <div className="mx-auto max-w-xl px-6 py-20 text-center">
          <div className="clynx-gradient-border rounded-2xl p-8">
            <AlertTriangleIcon className="mx-auto h-10 w-10 text-amber-500" />
            <h1 className="mt-4 font-display text-xl font-bold text-text-primary">
              Something went wrong
            </h1>
            <p className="mt-2 text-sm text-text-secondary">{this.state.message}</p>
            <button
              type="button"
              onClick={() => window.location.reload()}
              className="clynx-btn-chamfer mt-6 px-5 py-2 text-sm"
            >
              Reload Registry
            </button>
          </div>
        </div>
      );
    }

    return this.props.children;
  }
}
