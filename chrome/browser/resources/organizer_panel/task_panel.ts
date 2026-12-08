// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import {browserProxyFactory} from './organizer_panel.mojom-webui.js';
import type {TaskSnapshot, TaskTab} from './organizer_panel.mojom-webui.js';
import {GROUPING_INSTRUCTION, groupingInput, groupingSchema, readResult} from './task_inference.js';
import type {Suggestion} from './task_inference.js';
import {TaskWindow} from './task_window.js';
import type {PlacementChange, TabPlacement, TaskGroup} from './task_window.js';

const ru = document.documentElement.lang.startsWith('ru');
const label = (en: string, russian: string) => ru ? russian : en;
function element<K extends keyof HTMLElementTagNameMap>(
    tag: K, text = '', cls = ''): HTMLElementTagNameMap[K] {
  const el = document.createElement(tag);
  el.textContent = text;
  el.className = cls;
  return el;
}
function button(text: string, run: () => void, description = text) {
  const el = element('button', text);
  el.type = 'button';
  el.title = description;
  el.setAttribute('aria-label', description);
  el.onclick = run;
  return el;
}
const freeName = label('Free tabs', 'Свободные вкладки');
const cancel = label('Cancel', 'Отмена');
const apply = label('Apply', 'Применить');
interface Saved {
  version: number;
  groups: TaskGroup[];
  tabs: TabPlacement[];
  model: string;
  dismissed: string[];
  expanded: Array<[string, boolean]>;
}
interface DraftSuggestion extends Suggestion {
  revisions: Map<number, number>;
}
const ideaKey = (idea: Suggestion) => JSON.stringify([
  idea.name.trim().toLocaleLowerCase(),
  [...idea.tabs].sort((a, b) => a - b),
]);
const now = () => Date.now();

class TaskSidebar extends HTMLElement {
  private handler_ = browserProxyFactory.getInstance().handler;
  private window_ = new TaskWindow();
  private windowId_ = -1;
  private meta_ = new Map<number, TaskTab>();
  private expanded_ = new Map<string, boolean>();
  private dismissed_ = new Set<string>();
  private suggestions_: DraftSuggestion[] = [];
  private deferred_: PlacementChange[] = [];
  private model_ = '';
  private message_ = '';
  private requestKey_ = '';
  private retry_ = 0;
  private busy_ = false;
  private shown_ = false;
  private epoch_ = 0;
  private nextPoll_: number|null = null;
  private signature_ = '';
  private saved_ = '';
  private dragging_: number|null = null;
  private undo_: (() => void)|null = null;
  private main_ = element('main');
  private dialog_ = element('dialog');

  connectedCallback() {
    this.replaceChildren(this.main_, this.dialog_);
    void this.poll_();
  }

  disconnectedCallback() {
    if (this.nextPoll_ !== null)
      window.clearTimeout(this.nextPoll_);
    ++this.epoch_;
  }

  private restore_(snapshot: TaskSnapshot) {
    this.window_ = new TaskWindow();
    this.windowId_ = snapshot.windowId;
    this.meta_.clear();
    this.expanded_.clear();
    this.suggestions_ = [];
    this.dismissed_.clear();
    this.model_ = '';
    this.busy_ = false;
    this.undo_ = null;
    this.deferred_ = [];
    this.requestKey_ = '';
    this.saved_ = snapshot.placement;
    ++this.epoch_;
    if (!snapshot.placement)
      return;
    try {
      const data: Saved = JSON.parse(snapshot.placement);
      if (data.version !== 1)
        return;
      this.window_.groups = new Map(data.groups.map(g => [g.id, g]));
      this.window_.tabs = new Map(data.tabs.map(t => [t.id, t]));
      this.expanded_ = new Map(data.expanded);
      this.dismissed_ = new Set(
          data.dismissed.map(key => JSON.stringify(JSON.parse(key))));
      this.model_ = data.model;
    } catch {
      this.message_ = label(
          'Could not read saved groups',
          'Не удалось прочитать сохранённые группы');
    }
  }

  private save_() {
    if (this.windowId_ < 0)
      return;
    const value: Saved = {
      version: 1,
      groups: [...this.window_.groups.values()],
      tabs: [...this.window_.tabs.values()],
      model: this.model_,
      dismissed: [...this.dismissed_],
      expanded: [...this.expanded_],
    };
    const placement = JSON.stringify(value);
    if (placement !== this.saved_) {
      this.handler_.saveTaskPlacement(this.windowId_, placement);
      this.saved_ = placement;
    }
  }

  private async poll_() {
    try {
      const savedAtRequest = this.saved_;
      const {snapshot} = await this.handler_.getTaskSnapshot();
      if (!this.isConnected || !snapshot || this.saved_ !== savedAtRequest)
        return;
      if (this.windowId_ !== snapshot.windowId ||
          this.saved_ !== snapshot.placement) {
        this.restore_(snapshot);
      }
      this.meta_ = new Map(snapshot.tabs.map(t => [t.id, t]));
      for (const id of this.window_.tabs.keys()) {
        if (!this.meta_.has(id))
          this.window_.close(id);
      }
      this.window_.active = null;
      for (const tab of snapshot.tabs) {
        this.window_.open(tab.id, tab.opened || now());
        const record = this.window_.tabs.get(tab.id)!;
        record.visited = Math.max(record.visited, tab.visited);
        record.inputProtected = tab.inputProtected;
        record.interacted =
            Math.max(record.interacted, Math.floor(tab.interacted));
        if (tab.active)
          this.window_.active = tab.id;
      }
      const ready = this.deferred_.filter(m => m.tab !== this.window_.active);
      this.deferred_ =
          this.deferred_.filter(m => m.tab === this.window_.active);
      this.window_.apply(ready, true, now());
      this.save_();
      const visual = JSON.stringify([
        snapshot.tabs.map(t => [t.id, t.title, t.active, t.visited]),
        [...this.window_.tabs.values()].map(t => [t.group, t.pinned]),
        this.windowId_,
      ]);
      if (visual !== this.signature_ && this.dragging_ === null) {
        this.render_();
        this.signature_ = visual;
      }
      if (!this.shown_) {
        this.handler_.showUI();
        this.shown_ = true;
      }
      if (this.model_ && !this.busy_ && !this.dialog_.open && now() >= this.retry_) {
        void this.infer_(false);
      }
    } finally {
      if (this.isConnected)
        this.nextPoll_ = window.setTimeout(() => this.poll_(), 500);
    }
  }

  private changed_() {
    this.save_();
    if (this.dragging_ === null) this.render_();
    else this.signature_ = '';
  }
  private groupName_(id: string|null) {
    return id === null ? freeName :
                         this.window_.groups.get(id)?.name ?? freeName;
  }
  private activate_(id: number) {
    this.handler_.activateTaskTab(this.windowId_, id);
  }
  private title_(id: number) {
    return this.meta_.get(id)?.title || this.meta_.get(id)?.url ||
        label('Untitled tab', 'Без названия');
  }

  private move_(id: number, target: string|null) {
    const current = this.window_.tabs.get(id);
    if (!current)
      return;
    const old = {...current};
    const former = old.group ? this.window_.groups.get(old.group) : undefined;
    if (!this.window_.moveManually(id, target, now()))
      return;
    const revision = current.revision;
    this.undo_ = () => {
      const tab = this.window_.tabs.get(id);
      if (!tab || tab.revision !== revision)
        return;
      if (former && !this.window_.groups.has(former.id)) {
        this.window_.groups.set(former.id, former);
      }
      this.window_.moveManually(id, old.group, now());
      tab.manual = old.manual;
    };
    this.changed_();
  }

  private dropTarget_(node: HTMLElement, target: string|null) {
    node.ondragover = e => {
      if (this.dragging_ === null)
        return;
      e.preventDefault();
      node.classList.add('drop');
    };
    node.ondragleave = () => node.classList.remove('drop');
    node.ondrop = e => {
      e.preventDefault();
      const id = this.dragging_;
      this.dragging_ = null;
      node.classList.remove('drop');
      if (id !== null)
        this.move_(id, target);
    };
  }

  private modal_(title: string, content: HTMLElement[]) {
    this.dialog_.replaceChildren(
        element('h2', title), ...content,
        button(cancel, () => this.dialog_.close()));
    if (!this.dialog_.open)
      this.dialog_.showModal();
  }

  private row_(tab: TabPlacement, shortcut: boolean) {
    const row = element('div', '', 'task-row');
    const grip = element('span', '⠿', 'grip');
    grip.draggable = true;
    grip.title = label('Drag to a group', 'Перетащить в группу');
    grip.ondragstart = e => {
      this.dragging_ = tab.id;
      e.dataTransfer?.setData('text/plain', String(tab.id));
      if (e.dataTransfer)
        e.dataTransfer.effectAllowed = 'move';
    };
    grip.ondragend = () => {
      this.dragging_ = null;
    };
    const title = button(this.title_(tab.id), () => this.activate_(tab.id));
    title.className = 'task-name';
    title.dataset['focus'] = String(tab.id) + ':' + String(shortcut);
    if (tab.id === this.window_.active) {
      row.classList.add('active');
      title.setAttribute('aria-current', 'page');
    }
    const menu = button(
        '⋯', () => this.rowMenu_(tab.id),
        label('Tab actions', 'Действия с вкладкой'));
    row.append(grip, title);
    if (shortcut)
      row.append(element('small', this.groupName_(tab.group)));
    else if (tab.pinned)
      row.append(element('small', '📌'));
    row.append(menu);
    return row;
  }

  private rowMenu_(id: number) {
    const tab = this.window_.tabs.get(id);
    if (!tab)
      return;
    const select = element('select');
    select.setAttribute('aria-label', label('Destination', 'Назначение'));
    select.add(new Option(freeName, ''));
    for (const group of this.window_.groups.values()) {
      select.add(new Option(group.name, group.id));
    }
    select.value = tab.group ?? '';
    this.modal_(this.title_(id), [
      button(
          tab.pinned ? label('Unpin', 'Открепить') :
                       label('Pin tab', 'Закрепить вкладку'),
          () => {
            this.window_.pinTab(id, !tab.pinned, now());
            this.dialog_.close();
            this.changed_();
          }),
      select,
      button(
          label('Move to', 'Переместить в…'),
          () => {
            this.dialog_.close();
            this.move_(id, select.value || null);
          }),
    ]);
  }

  private groupForm_(group?: TaskGroup) {
    const name = element('input');
    name.placeholder = label('Group name', 'Название группы');
    name.setAttribute('aria-label', name.placeholder);
    name.value = group?.name ?? '';
    const kind = element('select');
    kind.add(new Option(
        label('Add tabs manually', 'Добавлять вкладки вручную'), 'manual'));
    kind.add(new Option(
        label('Match tabs automatically', 'Подбирать вкладки автоматически'),
        'automatic'));
    const description = element('input');
    description.placeholder = label('Task description', 'Описание задачи');
    description.value = group?.description ?? '';
    const controls: HTMLElement[] = [name];
    if (!group)
      controls.push(kind);
    controls.push(description);
    controls.push(button(apply, () => {
      if (!name.value.trim()) {
        name.focus();
        return;
      }
      const g = group ?? {
        id: crypto.randomUUID(),
        kind: kind.value === 'manual' ? 'manual' : 'automatic',
        name: '',
        description: '',
        pinned: false,
      } as TaskGroup;
      g.name = name.value.trim();
      g.description = description.value.trim();
      this.window_.groups.set(g.id, g);
      this.dialog_.close();
      this.changed_();
    }));
    if (group)
      controls.push(button(
          group.pinned ? label('Unpin group', 'Открепить группу') :
                         label('Pin group', 'Закрепить группу'),
          () => {
            this.window_.pinGroup(group.id, !group.pinned, now());
            this.dialog_.close();
            this.changed_();
          }));
    this.modal_(
        group ? group.name : label('New group', 'Новая группа'), controls);
    name.focus();
  }

  private render_() {
    const focused = document.activeElement instanceof HTMLElement ?
        document.activeElement.dataset['focus'] :
        undefined;
    const root = document.createDocumentFragment();
    const groups = [...this.window_.groups.values()].sort(
        (a, b) => Number(b.pinned) - Number(a.pinned));
    const pinned =
        [...this.window_.tabs.values()]
            .filter(t => t.pinned)
            .sort((a, b) => b.visited - a.visited || b.opened - a.opened);
    const section = (name: string, rows: TabPlacement[]) => {
      if (!rows.length)
        return;
      root.append(element('h2', name), ...rows.map(t => this.row_(t, true)));
    };
    section(label('Pinned tabs', 'Закреплённые вкладки'), pinned);
    section(label('Recent', 'Недавние'), this.window_.recent());
    const header = element('div', '', 'group-header');
    header.append(
        element('h2', label('Groups', 'Группы')),
        button(
            '+', () => this.groupForm_(), label('New group', 'Новая группа')),
        button(
            label('Regroup all', 'Перегруппировать всё'),
            () => void this.infer_(true)));
    root.append(header);
    if (this.suggestions_.length) {
      root.append(button(
          label('Suggestions', 'Предложения') + ' · ' +
              this.suggestions_.length,
          () => this.reviewSuggestions_()));
    }
    for (const group of groups) {
      const bar = element('div', '', 'group-header');
      this.dropTarget_(bar, group.id);
      const open = this.expanded_.has(group.id);
      const arrow = button(open ? '▾' : '▸', () => {
        if (open)
          this.expanded_.delete(group.id);
        else
          this.expanded_.set(group.id, false);
        this.changed_();
      }, group.name);
      arrow.setAttribute('aria-expanded', String(open));
      const title = button(group.name, () => {
        if (!open)
          this.expanded_.set(group.id, false);
        const id = this.window_.groupTarget(group.id);
        if (id !== null)
          this.activate_(id);
        this.changed_();
      });
      title.className = 'task-name';
      bar.append(
          arrow, title,
          element(
              'small',
              (group.pinned ? '📌 ' : '') +
                  this.window_.members(group.id).length),
          button(
              '⋯', () => this.groupForm_(group),
              label('Group actions', 'Действия с группой')));
      root.append(bar);
      if (open) {
        const all = this.expanded_.get(group.id)!;
        const {visible, hidden} = this.window_.compactGroup(group.id, all);
        root.append(...visible.map(t => this.row_(t, false)));
        if (hidden ||
            (all && this.window_.compactGroup(group.id, false).hidden)) {
          root.append(button(
              all ? label('Show less', 'Показать меньше') :
                    label('Show more', 'Показать ещё') + ' ' + hidden,
              () => {
                this.expanded_.set(group.id, !all);
                this.changed_();
              }));
        }
      }
    }
    const free = element('h2', freeName);
    this.dropTarget_(free, null);
    root.append(
        free, ...this.window_.members(null).map(t => this.row_(t, false)));
    const footer = element('footer');
    footer.append(button(
        this.model_ || label('Choose Ollama model', 'Выбрать модель Ollama'),
        () => void this.chooseModel_()));
    if (this.undo_)
      footer.append(button(label('Undo', 'Отменить'), () => {
        this.undo_?.();
        this.undo_ = null;
        this.changed_();
      }));
    const status = element('small', this.message_);
    status.setAttribute('role', 'status');
    footer.append(status);
    root.append(footer);
    this.main_.replaceChildren(root);
    if (focused && !this.dialog_.open) {
      [...this.main_.querySelectorAll<HTMLElement>('[data-focus]')]
          .find(el => el.dataset['focus'] === focused)
          ?.focus();
    }
  }

  private async chooseModel_() {
    const {response} = await this.handler_.listLocalModels();
    const select = element('select');
    select.add(new Option(label('Manual only', 'Только ручная работа'), ''));
    let status = '';
    try {
      const {models} = JSON.parse(response);
      for (const model of models) {
        if (typeof model.name === 'string' && !model.remote_model &&
            !model.remote_host && !model.name.endsWith(':cloud'))
          select.add(new Option(model.name));
      }
      if (select.length === 1)
        status =
            label('No local models installed', 'Локальных моделей пока нет');
    } catch {
      status = label('Ollama is unavailable', 'Ollama недоступен');
    }
    select.value = this.model_;
    this.modal_(label('Local Ollama model', 'Локальная модель Ollama'), [
      select,
      element('small', status),
      button(
          apply,
          () => {
            this.model_ = select.value;
            ++this.epoch_;
            this.busy_ = false;
            this.requestKey_ = '';
            this.retry_ = 0;
            this.deferred_ = [];
            this.suggestions_ = [];
            this.message_ = '';
            this.dialog_.close();
            this.changed_();
          }),
    ]);
  }

  private async infer_(regroup: boolean) {
    if (regroup) {
      this.deferred_ = [];
      this.requestKey_ = '';
    }
    if (!this.model_) {
      if (regroup)
        await this.chooseModel_();
      return;
    }
    const pages = [...this.meta_.values()].map(
        t => ({...t, opener: t.opener < 0 ? null : t.opener}));
    const input = groupingInput(this.window_, pages, regroup);
    if (!input.tabs.length) {
      if (regroup) {
        this.preview_([], []);
        this.render_();
      }
      return;
    }
    const key = JSON.stringify(input);
    if (!regroup && (key === this.requestKey_ || !input.tabs.length))
      return;
    const epoch = ++this.epoch_;
    this.busy_ = true;
    const revisions = new Map(
        input.tabs.map(t => [t.id, this.window_.tabs.get(t.id)!.revision]));
    try {
      const {response} = await this.handler_.queryLocalModel(
          this.windowId_, this.model_, GROUPING_INSTRUCTION, key,
          JSON.stringify(groupingSchema(input)));
      if (epoch !== this.epoch_)
        return;
      const latest = await this.handler_.getTaskSnapshot();
      if (epoch !== this.epoch_ || !latest.snapshot ||
          latest.snapshot.windowId !== this.windowId_)
        return;
      const pagesNow = new Map(latest.snapshot.tabs.map(t => [t.id, t]));
      this.window_.active =
          latest.snapshot.tabs.find(t => t.active)?.id ?? null;
      const currentGroups = [...this.window_.groups.values()].map(
          ({id, name, kind, description}) => ({id, name, kind, description}));
      if (JSON.stringify(input.groups) !== JSON.stringify(currentGroups))
        return;
      const result = readResult(
          JSON.parse(response).response, new Set(revisions.keys()),
          this.window_.groups);
      const current = (id: number) => {
        const observed = pagesNow.get(id);
        const sent = pages.find(t => t.id === id);
        return !!observed && !!sent && observed.url === sent.url &&
            observed.title === sent.title &&
            revisions.get(id) === this.window_.tabs.get(id)?.revision;
      };
      const moves = result.moves.filter(m => current(m.id))
                        .map(m => this.window_.propose(m.id, m.target))
                        .filter((m): m is PlacementChange => m !== null);
      const ideas =
          result.suggestions
              .map(s => ({...s, tabs: s.tabs.filter(current), revisions}))
              .filter(
                  s => s.tabs.length >= 2 &&
                      (regroup || !this.dismissed_.has(ideaKey(s))));
      this.message_ = '';
      if (regroup) {
        this.preview_(moves, ideas);
      } else {
        this.requestKey_ = key;
        this.window_.apply(moves, true, now());
        this.deferred_ = moves.filter(m => m.tab === this.window_.active);
        this.suggestions_ = ideas;
      }
      this.changed_();
    } catch {
      if (epoch === this.epoch_) {
        this.message_ = label(
            'Ollama unavailable or returned an invalid answer',
            'Ollama недоступен или вернул некорректный ответ');
        this.retry_ = now() + 30000;
        this.render_();
      }
    } finally {
      if (epoch === this.epoch_)
        this.busy_ = false;
    }
  }

  private check_(text: string) {
    const control = element('input');
    control.type = 'checkbox';
    control.checked = true;
    const row = element('label');
    row.append(control, document.createTextNode(text));
    return {row, control};
  }

  private suggestionForm_(idea: DraftSuggestion, preview = false) {
    const section = element('fieldset');
    const name = element('input');
    name.value = idea.name;
    name.setAttribute('aria-label', label('Group name', 'Название группы'));
    section.append(name);
    const choices = idea.tabs.map(id => {
      const tab = this.window_.tabs.get(id);
      const losesProtection =
          !!tab && !tab.pinned && this.window_.protected(tab);
      const destination = preview && tab ?
          (' · ' + this.groupName_(tab.group) + ' → ' + idea.name) :
          '';
      const warning = losesProtection ?
          label(
              ' · Loses auto-close protection',
              ' · Вкладка потеряет защиту от автозакрытия') :
          '';
      const {row, control} =
          this.check_(this.title_(id) + destination + warning);
      section.append(row);
      return {id, control, losesProtection};
    });
    const accept = () => {
      const ids = choices
                      .filter(
                          c => c.control.checked &&
                              idea.revisions.get(c.id) ===
                                  this.window_.tabs.get(c.id)?.revision &&
                              !this.window_.tabs.get(c.id)?.manual)
                      .map(c => c.id);
      if (!ids.length || !name.value.trim())
        return [];
      const id = crypto.randomUUID();
      this.window_.groups.set(id, {
        id,
        name: name.value.trim(),
        kind: 'suggested',
        pinned: false,
        description: ''
      });
      const changes = ids.map(t => this.window_.propose(t, id))
                          .filter((m): m is PlacementChange => !!m);
      for (const change of changes) {
        change.losesProtection =
            choices.find(c => c.id === change.tab)!.losesProtection;
      }
      const result = this.window_.apply(changes, false, now());
      if (result.review.length) {
        // Keep the group as a target while renewed consent is pending.
        return result.review;
      }
      if (!this.window_.members(id).length)
        this.window_.groups.delete(id);
      return [];
    };
    return {section, accept};
  }

  private reviewSuggestions_() {
    const items = this.suggestions_.map(idea => {
      const {section, accept} = this.suggestionForm_(idea);
      const finish = () => {
        this.suggestions_ = this.suggestions_.filter(s => s !== idea);
        this.dismissed_.add(ideaKey(idea));
        this.dialog_.close();
        this.changed_();
      };
      section.append(button(label('Create group', 'Создать группу'), () => {
                       const review = accept();
                       finish();
                       if (review.length)
                         this.preview_(review, []);
                     }), button(label('Dismiss', 'Отклонить'), finish));
      return section;
    });
    this.modal_(label('Suggestions', 'Предложения'), items);
  }

  private preview_(moves: PlacementChange[], ideas: DraftSuggestion[]) {
    if (!moves.length && !ideas.length) {
      this.message_ =
          label('Tabs are already grouped', 'Вкладки уже распределены');
      return;
    }
    const choices = moves.map(m => {
      const warning = m.losesProtection ?
          label(
              ' · Loses auto-close protection',
              ' · Вкладка потеряет защиту от автозакрытия') :
          '';
      return {
        ...this.check_(
            this.title_(m.tab) + ' · ' + this.groupName_(m.source) + ' → ' +
            this.groupName_(m.target) + warning),
        move: m
      };
    });
    const sets = ideas.map(s => this.suggestionForm_(s, true));
    this.modal_(label('Review changes', 'Изменения групп'), [
      ...choices.map(c => c.row),
      ...sets.map(s => s.section),
      button(
          apply,
          () => {
            const result = this.window_.apply(
                choices.filter(c => c.control.checked).map(c => c.move), false,
                now());
            for (const set of sets)
              result.review.push(...set.accept());
            this.dialog_.close();
            if (result.review.length)
              this.preview_(result.review, []);
            this.changed_();
          }),
    ]);
  }
}
customElements.define('task-sidebar', TaskSidebar);
