// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

export type GroupKind = 'manual'|'automatic'|'suggested';
export interface TaskGroup {
  id: string;
  name: string;
  description: string;
  kind: GroupKind;
  pinned: boolean;
}

export interface TabPlacement {
  id: number;
  group: string|null;
  pinned: boolean;
  manual: boolean;
  opened: number;
  visited: number;
  interacted: number;
  inputProtected?: boolean;
  revision: number;
}

export interface PlacementChange {
  tab: number;
  source: string|null;
  target: string|null;
  revision: number;
  losesProtection: boolean;
}

export class TaskWindow {
  groups = new Map<string, TaskGroup>();
  tabs = new Map<number, TabPlacement>();
  active: number|null = null;
  private visitSequence_ = 0;

  open(id: number, now: number): void {
    if (!this.tabs.has(id)) {
      this.tabs.set(id, {
        id,
        opened: now,
        interacted: now,
        visited: 0,
        group: null,
        manual: false,
        pinned: false,
        revision: 0,
      });
    }
  }

  activate(id: number, now: number): void {
    const next = this.tabs.get(id);
    if (!next || this.active === id) {
      return;
    }
    const previous =
        this.active === null ? undefined : this.tabs.get(this.active);
    if (previous) {
      previous.interacted = now;
    }
    this.active = id;
    next.visited = ++this.visitSequence_;
    next.interacted = now;
  }

  close(id: number): void {
    const tab = this.tabs.get(id);
    this.tabs.delete(id);
    if (this.active === id) {
      this.active = null;
    }
    this.removeEmptyGroup_(tab?.group ?? null);
  }

  recent(): TabPlacement[] {
    return [...this.tabs.values()]
        .filter(tab => tab.visited > 0 && tab.id !== this.active)
        .sort(compareVisits)
        .slice(0, 5);
  }

  members(group: string|null): TabPlacement[] {
    return [...this.tabs.values()]
        .filter(tab => tab.group === group)
        .sort(
            (a, b) =>
                Number(b.pinned) - Number(a.pinned) || compareVisits(a, b));
  }

  groupTarget(group: string): number|null {
    return this.members(group).sort(compareVisits)[0]?.id ?? null;
  }

  compactGroup(group: string, expanded: boolean):
      {visible: TabPlacement[], hidden: number} {
    const members = this.members(group);
    const pins = members.filter(tab => tab.pinned).length;
    const visible = expanded ? members : members.slice(0, pins + 5);
    return {visible, hidden: members.length - visible.length};
  }

  protected(tab: TabPlacement, group: string|null = tab.group): boolean {
    return tab.pinned || (group !== null && !!this.groups.get(group)?.pinned);
  }

  expired(id: number, now: number): boolean {
    const tab = this.tabs.get(id);
    if (!tab || id === this.active || this.protected(tab)) {
      return false;
    }
    const hours = tab.group === null ? 24 : 72;
    return now - tab.interacted >= hours * 3600000;
  }

  pinTab(id: number, pinned: boolean, now: number): void {
    const tab = this.tabs.get(id);
    if (!tab || tab.pinned === pinned) {
      return;
    }
    tab.pinned = pinned;
    tab.revision++;
    if (!this.protected(tab)) {
      tab.interacted = now;
    }
  }

  pinGroup(id: string, pinned: boolean, now: number): void {
    const group = this.groups.get(id);
    if (!group || group.pinned === pinned) {
      return;
    }
    group.pinned = pinned;
    for (const tab of this.members(id)) {
      if (!tab.pinned && !pinned) {
        tab.interacted = now;
      }
    }
    this.removeEmptyGroup_(id);
  }

  moveManually(id: number, target: string|null, now: number): boolean {
    const tab = this.tabs.get(id);
    if (!tab || (target !== null && !this.groups.has(target))) {
      return false;
    }
    const source = tab.group;
    tab.manual = true;
    tab.revision++;
    if (target !== source) {
      tab.group = target;
      tab.interacted = now;
      this.removeEmptyGroup_(source);
    }
    return true;
  }

  propose(id: number, target: string|null): PlacementChange|null {
    const tab = this.tabs.get(id);
    if (!tab || tab.manual || target === tab.group ||
        (tab.group !== null && this.groups.get(tab.group)?.kind === 'manual') ||
        (target !== null &&
         (!this.groups.has(target) ||
          this.groups.get(target)!.kind === 'manual'))) {
      return null;
    }
    return {
      tab: id,
      source: tab.group,
      target,
      revision: tab.revision,
      losesProtection: this.protected(tab) && !this.protected(tab, target),
    };
  }

  apply(changes: PlacementChange[], background: boolean, now: number):
      {applied: number[], review: PlacementChange[]} {
    const applied: number[] = [];
    const review: PlacementChange[] = [];
    const sources = new Set<string|null>();
    for (const change of changes) {
      const current = this.propose(change.tab, change.target);
      if (!current || current.source !== change.source ||
          current.revision !== change.revision) {
        continue;
      }
      if (background &&
          (this.active === current.tab || current.source !== null)) {
        continue;
      }
      if (current.losesProtection && !change.losesProtection) {
        review.push(current);
        continue;
      }
      const tab = this.tabs.get(current.tab)!;
      sources.add(tab.group);
      tab.group = current.target;
      tab.revision++;
      if (current.losesProtection) {
        tab.interacted = now;
      }
      applied.push(tab.id);
    }
    for (const source of sources) {
      this.removeEmptyGroup_(source);
    }
    return {applied, review};
  }

  private removeEmptyGroup_(id: string|null): void {
    if (id !== null && !this.groups.get(id)?.pinned &&
        ![...this.tabs.values()].some(tab => tab.group === id)) {
      this.groups.delete(id);
    }
  }
}

function compareVisits(a: TabPlacement, b: TabPlacement): number {
  return b.visited - a.visited || b.opened - a.opened || b.id - a.id;
}
