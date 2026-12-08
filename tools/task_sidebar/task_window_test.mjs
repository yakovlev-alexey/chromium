// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import assert from 'node:assert/strict';
import test from 'node:test';

import {TaskWindow} from '../../chrome/browser/resources/organizer_panel/task_window.ts';

const hour = 3600000;
function windowWithTabs(count) {
  const state = new TaskWindow();
  for (let id = 1; id <= count; id++)
    state.open(id, id);
  return state;
}
function group(state, id, kind = 'automatic', pinned = false) {
  state.groups.set(id, {id, name: id, description: '', kind, pinned});
}

test('recent shortcuts are unique visited open tabs in the same window', () => {
  const w = windowWithTabs(7);
  for (let id = 1; id <= 6; id++)
    w.activate(id, 10);
  assert.deepEqual(w.recent().map(t => t.id), [5, 4, 3, 2, 1]);
  w.activate(2, 10);
  assert.deepEqual(w.recent().map(t => t.id), [6, 5, 4, 3, 1]);
  w.close(4);
  assert.deepEqual(w.recent().map(t => t.id), [6, 5, 3, 1]);
  assert.deepEqual(windowWithTabs(3).recent(), []);
});

test('pinned aliases do not consume the five normal slots', () => {
  const w = windowWithTabs(9);
  group(w, 'release');
  for (const id of w.tabs.keys())
    w.moveManually(id, 'release', 0);
  w.pinTab(1, true, 0);
  const {visible, hidden} = w.compactGroup('release', false);
  assert.deepEqual(visible.map(t => t.id), [1, 9, 8, 7, 6, 5]);
  assert.equal(hidden, 3);
  assert.equal(w.compactGroup('release', true).visible.length, 9);
  assert.equal(w.groupTarget('release'), 9);
  w.activate(2, 1);
  w.activate(3, 2);
  w.close(3);
  assert.equal(w.groupTarget('release'), 2);
});

test(
    'stale inference cannot overwrite a manual move or affect selected tab',
    () => {
      const w = windowWithTabs(3);
      group(w, 'release');
      group(w, 'manual', 'manual');
      const changes = [1, 2, 3].map(id => w.propose(id, 'release'));
      w.activate(1, 4);
      w.moveManually(2, 'manual', 5);
      assert.deepEqual(w.apply(changes, true, 6).applied, [3]);
      assert.equal(w.tabs.get(3).interacted, 3);
      assert.equal(w.propose(2, null), null);
      w.moveManually(2, null, 7);
      assert.equal(w.propose(2, 'release'), null);
      assert.equal(w.groups.has('manual'), false);
    });

test('bulk moves can exchange the last members of two groups', () => {
  const w = windowWithTabs(2);
  group(w, 'a');
  group(w, 'b');
  w.apply([w.propose(1, 'a'), w.propose(2, 'b')], false, 10);
  w.apply([w.propose(1, 'b'), w.propose(2, 'a')], false, 11);
  assert.deepEqual([...w.groups.keys()], ['a', 'b']);
  assert.equal(w.tabs.get(1).group, 'b');
});

test(
    'new loss of protection requires review and starts a full interval', () => {
      const w = windowWithTabs(2);
      group(w, 'a');
      w.apply([w.propose(1, 'a')], true, 2);
      const before = w.propose(1, null);
      w.pinGroup('a', true, 3);
      const pending = w.apply([before], false, 4);
      assert.deepEqual(pending.applied, []);
      assert.equal(pending.review[0].losesProtection, true);
      assert.deepEqual(w.apply(pending.review, false, 5).applied, [1]);
      assert.equal(w.groups.has('a'), true);
      assert.equal(w.expired(1, 5 + 24 * hour - 1), false);
      assert.equal(w.expired(1, 5 + 24 * hour), true);
    });

test(
    'selected tabs and pinned tabs are protected; group removal restarts age',
    () => {
      const w = windowWithTabs(3);
      group(w, 'a', 'manual', true);
      w.moveManually(1, 'a', 1);
      w.moveManually(2, 'a', 2);
      w.pinTab(2, true, 2);
      w.activate(3, 3);
      for (const id of w.tabs.keys())
        assert.equal(w.expired(id, 90 * hour), false);
      w.pinGroup('a', false, 90 * hour);
      assert.equal(w.expired(1, 162 * hour - 1), false);
      assert.equal(w.expired(1, 162 * hour), true);
      assert.equal(w.expired(2, 162 * hour), false);
    });
