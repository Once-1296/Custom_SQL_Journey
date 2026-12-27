// Tooltips for the benchmark charts (tools/docs/charts.py): any element with data-tip shows one
// on hover and on keyboard focus. data-tip-head is its heading; data-tip holds lines of
// "value<TAB>label" separated by newlines. Text goes in with textContent, never as HTML.
(function () {
  'use strict';
  let tooltip = null;
  let current = null;

  function element() {
    if (tooltip === null) {
      tooltip = document.createElement('div');
      tooltip.className = 'viz-tooltip';
      tooltip.setAttribute('role', 'tooltip');
      tooltip.hidden = true;
      document.body.appendChild(tooltip);
    }
    return tooltip;
  }

  function fill(target) {
    const box = element();
    box.replaceChildren();
    const head = target.getAttribute('data-tip-head');
    if (head) {
      const title = document.createElement('div');
      title.className = 'viz-tooltip-head';
      title.textContent = head;
      box.appendChild(title);
    }
    for (const line of (target.getAttribute('data-tip') || '').split('\n')) {
      if (!line) continue;
      const [value, label] = line.split('\t');
      const row = document.createElement('div');
      row.className = 'viz-tooltip-row';
      const strong = document.createElement('b');
      strong.textContent = value;
      row.appendChild(strong);
      if (label) {
        const span = document.createElement('span');
        span.textContent = label;
        row.appendChild(span);
      }
      box.appendChild(row);
    }
    box.hidden = false;
  }

  function place(x, y) {
    const box = element();
    const margin = 12;
    const width = box.offsetWidth;
    const height = box.offsetHeight;
    let left = x + margin;
    let top = y + margin;
    if (left + width > window.innerWidth - 8) left = Math.max(8, x - width - margin);
    if (top + height > window.innerHeight - 8) top = Math.max(8, y - height - margin);
    box.style.left = `${left}px`;
    box.style.top = `${top}px`;
  }

  function show(target, x, y) {
    if (target !== current) {
      current = target;
      fill(target);
    }
    place(x, y);
  }

  function hide() {
    current = null;
    if (tooltip !== null) tooltip.hidden = true;
  }

  // The innermost element with a tip wins: a dot inside a row shows the dot's.
  document.addEventListener('pointermove', (event) => {
    const target = event.target instanceof Element ? event.target.closest('[data-tip]') : null;
    if (target === null) {
      if (current !== null && document.activeElement !== current) hide();
      return;
    }
    show(target, event.clientX, event.clientY);
  });
  document.addEventListener('focusin', (event) => {
    const target = event.target instanceof Element ? event.target.closest('[data-tip]') : null;
    if (target === null) return;
    const box = target.getBoundingClientRect();
    show(target, box.left + Math.min(box.width / 2, 160), box.bottom);
  });
  document.addEventListener('focusout', hide);
  document.addEventListener('scroll', hide, { passive: true });
  document.addEventListener('keydown', (event) => {
    if (event.key === 'Escape') hide();
  });
})();
