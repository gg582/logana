"use client";

import { useEffect, useState } from "react";

export type ThemeMode = "dark" | "light";

export function useTheme() {
  const [theme, setTheme] = useState<ThemeMode>("dark");
  const [mounted, setMounted] = useState(false);

  useEffect(() => {
    const current = document.documentElement.getAttribute("data-theme");
    setTheme(current === "light" ? "light" : "dark");
    setMounted(true);
  }, []);

  const toggle = () => {
    const next: ThemeMode = theme === "dark" ? "light" : "dark";
    setTheme(next);
    document.documentElement.setAttribute("data-theme", next);
    try {
      localStorage.setItem("logana-theme", next);
    } catch {
      // ignore storage errors
    }
  };

  return { theme, toggle, mounted };
}

export function ThemeToggle({
  theme,
  onToggle,
  mounted,
}: {
  theme: ThemeMode;
  onToggle: () => void;
  mounted: boolean;
}) {
  const isLight = mounted && theme === "light";

  return (
    <button
      type="button"
      className="theme-toggle"
      onClick={onToggle}
      aria-label={isLight ? "Switch to dark glass theme" : "Switch to light glass theme"}
      title={isLight ? "Dark glass mode" : "Light glass mode"}
    >
      <span className="theme-toggle-icon" aria-hidden="true">
        {isLight ? "☀" : "☾"}
      </span>
      <span>{isLight ? "Light Glass" : "Dark Glass"}</span>
    </button>
  );
}
