// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors
// @ts-nocheck

import {getThemeColors, setCookie} from './theme.js';
import {downloadUrl, copyPngToClipboard} from './image-export.js';
import {isStaticMode} from './ui-utils.js';
import {createInterconnectMeshes} from './interconnect3d.js';

// window.THREE, set before main.js loads; a saved report has none.
const THREE = globalThis.THREE;

// Camera navigation tuning constants
const kRotationSensitivity = 2.0;
const kPanSensitivity = 0.002;
const kZoomInFactor = 0.9;
const kZoomOutFactor = 1.1;
const kMinDistanceFraction = 0.1;
const kMaxDistanceFraction = 20.0;
const kFitPadding = 1.1;
const kZScale = 2.0;
const kNearFarFactor = 2.0;
const kMinZNear = 10.0;
const kZFarSafetyMargin = 10000;
const kStackGapFactor = 0.15;
const kDrcBlinkIntervalMs = 300;
const kDrcBlinkToggles = 6;
const DEG2RAD = Math.PI / 180;

// Distinct color palette for chiplets (saturated, good contrast in 3D)
const CHIPLET_PALETTE = [
  0x4CAF50, // green
  0x2196F3, // blue
  0xFF9800, // orange
  0x9C27B0, // purple
  0x00BCD4, // cyan
  0xF44336, // red
  0x26A69A, // teal
  0x795548, // brown
  0xE91E63, // pink
  0x3F51B5, // indigo
];

// For each chiplet, compute an integer stacking slot so chiplets sharing the
// same z that overlap in XY are visually separated. Greedy lowest-slot fit:
// slot 0 is the natural z, slot 1 sits on top, etc.
function computeZOffsetSlots(chiplets) {
  const zOffsets = new Array(chiplets.length).fill(0);
  const zGroups = new Map();
  chiplets.forEach((chiplet, idx) => {
    const key = chiplet.z;
    if (!zGroups.has(key)) zGroups.set(key, []);
    zGroups.get(key).push({idx, chiplet});
  });

  for (const group of zGroups.values()) {
    if (group.length <= 1) continue;
    const slots = [];
    for (const {idx, chiplet} of group) {
      const ax1 = chiplet.x;
      const ay1 = chiplet.y;
      const ax2 = chiplet.x + chiplet.width;
      const ay2 = chiplet.y + chiplet.height;
      let placed = false;
      for (let s = 0; s < slots.length; s++) {
        const overlaps = slots[s].some(
            r => ax1 < r.x2 && ax2 > r.x1 && ay1 < r.y2 && ay2 > r.y1);
        if (!overlaps) {
          slots[s].push({x1: ax1, y1: ay1, x2: ax2, y2: ay2});
          zOffsets[idx] = s;
          placed = true;
          break;
        }
      }
      if (!placed) {
        slots.push([{x1: ax1, y1: ay1, x2: ax2, y2: ay2}]);
        zOffsets[idx] = slots.length - 1;
      }
    }
  }
  return zOffsets;
}

// The boxes a DRC marker is drawn with: its shapes, or else its bbox.
function drcRects(marker) {
  return marker.rects && marker.rects.length > 0 ? marker.rects
                                                 : [ marker.bbox ];
}

function sameDrcMarkers(markers, others) {
  return markers.length === others.length && markers.every((marker, i) => {
    const rects = drcRects(marker);
    const otherRects = drcRects(others[i]);
    return marker.key === others[i].key && rects.length === otherRects.length
           && rects.every((rect, j) => rect.length === otherRects[j].length
                                       && rect.every((v, k) => v === otherRects[j][k]));
  });
}

export class ThreeDViewerWidget {
  constructor(container, app) {
    this._app = app;
    this._container = container;
    this._element = document.createElement('div');
    this._element.className = 'three-d-viewer-widget';
    container.element.appendChild(this._element);

    if (!THREE) {
      if (isStaticMode(app)) {
        this._showInfo('The 3D view is not available in saved reports.');
      } else {
        this._showError('three.js is missing from the page.');
      }
      this._destroyed = true;
      return;
    }

    // Canvas container fills the widget; gives the absolute-positioned
    // tooltip a relative origin to anchor against.
    this._canvasContainer = document.createElement('div');
    this._canvasContainer.className = 'three-d-canvas-container';
    this._element.appendChild(this._canvasContainer);

    // Tooltip shown on chiplet hover (raycasting).
    this._tooltip = document.createElement('div');
    this._tooltip.className = 'or-tooltip';
    this._canvasContainer.appendChild(this._tooltip);

    this._showBumps = true;
    this._showLinks = true;
    this._showChipBodies = true;
    this._optionsOverlay = this._createOptionsOverlay();
    this._canvasContainer.appendChild(this._optionsOverlay);

    this._raycaster = new THREE.Raycaster();

    this._scene = new THREE.Scene();
    this._applyTheme();

    // Re-apply theme when document theme changes (light ↔ dark).
    this._themeObserver = new MutationObserver(() => {
      this._applyTheme();
      this.render();
    });
    this._themeObserver.observe(document.documentElement,
                                {attributes : true, attributeFilter : [ 'data-theme' ]});

    const aspect = container.width > 0 && container.height > 0
        ? container.width / container.height : 1;
    this._camera = new THREE.PerspectiveCamera(45, aspect, 10, 100000);
    this._camera.position.set(0, 0, 1000);

    try {
      // preserveDrawingBuffer keeps the framebuffer readable after render so
      // toDataURL() can capture it for PNG export.
      this._renderer = new THREE.WebGLRenderer(
          {antialias : true, preserveDrawingBuffer : true});
    } catch (err) {
      // WebGL context creation can fail when the browser has no working GPU
      // (software renderer + sandbox limits, GPU process crash, too many
      // contexts on the page). Show a clear in-widget message instead of
      // leaving the panel empty with only a console error.
      console.error('3D viewer: failed to create WebGL context:', err);
      this._showWebGLUnavailable(err);
      if (this._themeObserver) {
        this._themeObserver.disconnect();
        this._themeObserver = null;
      }
      this._destroyed = true;
      return;
    }
    this._renderer.setPixelRatio(window.devicePixelRatio);
    this._renderer.setSize(container.width, container.height);
    this._canvasContainer.appendChild(this._renderer.domElement);

    // Camera navigation state: quaternion-based rotation, distance-based
    // zoom, and screen-space pan.
    this._rotation = new THREE.Quaternion();
    this._distance = 1000;
    this._panX = 0;
    this._panY = 0;
    this._boundingRadius = 1;
    this._sceneCenter = new THREE.Vector3();

    // Mouse tracking
    this._mouseDown = false;
    this._mouseButton = -1;
    this._lastMousePos = {x : 0, y : 0};

    this._setupMouseHandlers();

    // Lighting: ambient + two directional lights for better depth perception
    const ambientLight = new THREE.AmbientLight(0xffffff, 0.5);
    this._scene.add(ambientLight);

    const keyLight = new THREE.DirectionalLight(0xffffff, 0.8);
    keyLight.position.set(1, 1, 1).normalize();
    this._scene.add(keyLight);

    const fillLight = new THREE.DirectionalLight(0xffffff, 0.3);
    fillLight.position.set(-1, -0.5, 0.5).normalize();
    this._scene.add(fillLight);

    container.on('resize', this.onResize.bind(this));
    container.on('open', this.onOpen.bind(this));
    container.on('destroy', this.onDestroy.bind(this));

    // Group for design objects
    this._designGroup = new THREE.Group();
    this._scene.add(this._designGroup);

    this._chipletMeshes =
        []; // tracks chiplet mesh → data for scene rebuild checks
    this._loading = false;
    this._destroyed = false;

    // Shared across all chiplet edges; created lazily and disposed in
    // onDestroy(). Marked with _shared so _clearScene() does not dispose it
    // when meshes are removed during a rebuild.
    this._edgeMaterial = null;
  }

  // ─── Mouse Handlers ────────────────────────────────────────────────

  _setupMouseHandlers() {
    const canvas = this._renderer.domElement;

    canvas.addEventListener('mousedown', (e) => {
      this._mouseDown = true;
      this._mouseButton = e.button;
      this._lastMousePos.x = e.clientX;
      this._lastMousePos.y = e.clientY;
      canvas.focus();
      e.preventDefault();
    });

    canvas.addEventListener('contextmenu', (e) => e.preventDefault());

    this._onMouseMove = (e) => {
      if (!this._mouseDown)
        return;

      const dx = e.clientX - this._lastMousePos.x;
      const dy = e.clientY - this._lastMousePos.y;
      this._lastMousePos.x = e.clientX;
      this._lastMousePos.y = e.clientY;

      if (dx === 0 && dy === 0)
        return;

      if (this._mouseButton === 0) {
        this._handleRotate(dx, dy);
      } else if (this._mouseButton === 2) {
        this._handlePan(dx, dy);
      }

      this._updateCamera();
    };

    this._onMouseUp = (e) => {
      if (this._mouseDown && e.button === this._mouseButton) {
        this._mouseDown = false;
        this._mouseButton = -1;
      }
    };

    window.addEventListener('mousemove', this._onMouseMove);
    window.addEventListener('mouseup', this._onMouseUp);

    canvas.addEventListener('wheel', (e) => {
      e.preventDefault();
      if (e.deltaY < 0) {
        this._distance *= kZoomInFactor;
      } else {
        this._distance *= kZoomOutFactor;
      }
      const minDist =
          Math.max(this._boundingRadius * kMinDistanceFraction, 1.0);
      const maxDist =
          Math.max(this._boundingRadius * kMaxDistanceFraction, minDist);
      this._distance = Math.max(minDist, Math.min(maxDist, this._distance));
      this._updateCamera();
    }, {passive : false});

    canvas.tabIndex = 0;
    canvas.style.outline = 'none';

    canvas.addEventListener('keydown', (e) => {
      if (e.key.toLowerCase() === 'f') {
        this.resetCamera();
      }
    });

    canvas.addEventListener('dblclick', (e) => {
      e.preventDefault();
      const markerKey = this._pickDrcMarkerKey(e);
      if (markerKey != null && this._app.drcWidget) {
        this._app.drcWidget.highlightMarkerByKey(markerKey, true);
        return;
      }
      this.resetCamera();
    });

    // Hover tooltip — only when not dragging.
    canvas.addEventListener('mousemove', (e) => {
      if (this._mouseDown) {
        this._hideTooltip();
        return;
      }
      this._updateTooltip(e);
    });

    canvas.addEventListener('mouseleave', () => { this._hideTooltip(); });
  }

  // Options overlay (top-left): toggles like "True Z" that affect how the
  // scene is rendered.  Mirrors app.useTrueZ so the cookie is the single
  // source of truth across page reloads.
  _createOptionsOverlay() {
    const overlay = document.createElement('div');
    overlay.className = 'three-d-options';
    const trueZLabel = document.createElement('label');
    trueZLabel.title = 'Render chiplets at their true Z '
        + '(disable stacking offset for overlapping chiplets at same Z).';
    const trueZCb = document.createElement('input');
    trueZCb.type = 'checkbox';
    trueZCb.checked = !!this._app.useTrueZ;
    trueZCb.addEventListener('change', () => {
      this._app.useTrueZ = trueZCb.checked;
      setCookie('or_use_true_z', trueZCb.checked ? '1' : '0');
      // or_use_true_z is part of the saved display state and no redraw
      // path pushes it (in static/saved-report mode the sync no-ops).
      this._app.syncDisplayState();
      this.refreshSceneForOptions();
    });
    trueZLabel.appendChild(trueZCb);
    trueZLabel.appendChild(document.createTextNode('True Z (no stacking)'));
    overlay.appendChild(trueZLabel);
    for (const [key, text, title] of [
      ['_showBumps', 'Bumps', 'Physical bump footprints at region surfaces'],
      ['_showLinks', 'Net links', 'Logical connectivity, not routed wires'],
      ['_showChipBodies', 'Chip bodies', 'Show solid die bodies'],
    ]) {
      const label = document.createElement('label');
      label.title = title;
      const checkbox = document.createElement('input');
      checkbox.type = 'checkbox';
      checkbox.checked = this[key];
      checkbox.addEventListener('change', () => {
        this[key] = checkbox.checked;
        this._updateInterconnectVisibility();
        this.render();
      });
      label.appendChild(checkbox);
      label.appendChild(document.createTextNode(text));
      overlay.appendChild(label);
    }

    // PNG export (2x) + copy-to-clipboard of the current 3D view.
    const btnRow = document.createElement('div');
    btnRow.style.cssText = 'margin-top:4px; display:flex; gap:4px;';
    const savePng = document.createElement('button');
    savePng.className = 'or-btn or-btn-sm';
    savePng.textContent = 'Save PNG';
    savePng.title = 'Save the 3D view as a PNG image (2x resolution)';
    savePng.addEventListener('click', () => this._exportPng(2));
    const copyBtn = document.createElement('button');
    copyBtn.className = 'or-btn or-btn-sm';
    copyBtn.textContent = 'Copy';
    copyBtn.title = 'Copy the 3D view image to the clipboard';
    copyBtn.addEventListener('click', () => this._copyImage(2));
    btnRow.appendChild(savePng);
    btnRow.appendChild(copyBtn);
    overlay.appendChild(btnRow);
    return overlay;
  }

  // Render at `scale`x the current pixel ratio into the WebGL buffer and
  // return a PNG data URL (restoring the ratio afterwards).
  _capturePng(scale = 2) {
    if (!this._renderer) return null;
    const r = this._renderer;
    const w = r.domElement.clientWidth || r.domElement.width;
    const h = r.domElement.clientHeight || r.domElement.height;
    const prevRatio = r.getPixelRatio();
    try {
      r.setPixelRatio(prevRatio * scale);
      r.setSize(w, h, false);
      this.render();
      return r.domElement.toDataURL('image/png');
    } finally {
      r.setPixelRatio(prevRatio);
      r.setSize(w, h, false);
      this.render();
    }
  }

  _exportPng(scale = 2) {
    const url = this._capturePng(scale);
    if (url) downloadUrl(url, '3d-view.png');
  }

  async _copyImage(scale = 2) {
    const url = this._capturePng(scale);
    if (url) await copyPngToClipboard(url);
  }

  _setRaycasterFromEvent(event) {
    const canvas = this._renderer.domElement;
    const rect = canvas.getBoundingClientRect();
    const ndc = new THREE.Vector2(
        ((event.clientX - rect.left) / rect.width) * 2 - 1,
        -(((event.clientY - rect.top) / rect.height) * 2 - 1));
    this._raycaster.setFromCamera(ndc, this._camera);
  }

  _updateTooltip(event) {
    if (!this._chipletMeshes.length) {
      this._hideTooltip();
      return;
    }

    this._setRaycasterFromEvent(event);
    const meshes = this._chipletMeshes.map((m) => m.mesh)
                       .filter(mesh => mesh.visible);
    const hits = this._raycaster.intersectObjects(meshes, false);
    if (hits.length === 0) {
      this._hideTooltip();
      return;
    }

    const hitMesh = hits[0].object;
    const entry = this._chipletMeshes.find((m) => m.mesh === hitMesh);
    if (!entry) {
      this._hideTooltip();
      return;
    }

    this._tooltip.textContent = entry.data.name;
    this._tooltip.style.display = 'block';
    // Position relative to canvas container (tooltip is its child).
    const containerRect = this._canvasContainer.getBoundingClientRect();
    this._tooltip.style.left = (event.clientX - containerRect.left + 12) + 'px';
    this._tooltip.style.top = (event.clientY - containerRect.top + 12) + 'px';
  }

  _hideTooltip() {
    if (this._tooltip) {
      this._tooltip.style.display = 'none';
    }
  }

  // The picked marker's key: its id alone repeats across categories.
  _pickDrcMarkerKey(event) {
    if (!this._drcHitboxMesh || !this._drcHitboxMarkerKeys) return null;
    this._setRaycasterFromEvent(event);
    const hits = this._raycaster.intersectObject(this._drcHitboxMesh, false);
    if (hits.length === 0) return null;
    const instanceId = hits[0].instanceId;
    if (instanceId == null) return null;
    return this._drcHitboxMarkerKeys[instanceId] ?? null;
  }

  // Quaternion-based rotation: axis perpendicular to mouse movement in
  // screen space, angle proportional to drag distance.
  _handleRotate(dx, dy) {
    const length = Math.sqrt(dx * dx + dy * dy);
    if (length < 0.001)
      return;

    // Axis = normalize(diff.y, diff.x, 0)
    const axis = new THREE.Vector3(dy / length, dx / length, 0);
    const angleDeg = length / kRotationSensitivity;
    const deltaQuat =
        new THREE.Quaternion().setFromAxisAngle(axis, angleDeg * DEG2RAD);

    const newRotation = deltaQuat.clone().multiply(this._rotation);

    // Constraint: prevent viewing from below (Z must stay up)
    const zUp = new THREE.Vector3(0, 0, 1).applyQuaternion(newRotation);
    if (zUp.z >= 0) {
      this._rotation.copy(newRotation);
    } else {
      // Try yaw-only rotation (horizontal component)
      const yawAxis = new THREE.Vector3(0, 1, 0);
      const yawAngle = (dx / kRotationSensitivity) * DEG2RAD;
      const yawQuat =
          new THREE.Quaternion().setFromAxisAngle(yawAxis, yawAngle);
      const yawRotation = yawQuat.clone().multiply(this._rotation);
      const zUpYaw = new THREE.Vector3(0, 0, 1).applyQuaternion(yawRotation);
      if (zUpYaw.z >= 0) {
        this._rotation.copy(yawRotation);
      }
    }
  }

  // Pan: screen-space offset scaled by distance.
  _handlePan(dx, dy) {
    const scale = this._distance * kPanSensitivity;
    this._panX += dx * scale;
    this._panY -= dy * scale; // Y inverted (screen coords -> world)
  }

  // Reconstruct camera transform from state:
  //   modelView = translate(panX, panY, -distance) * rotate(rotation)
  _updateCamera() {
    // Dynamic near/far planes (depend on distance and scene bounds)
    const safeSize = Math.max(this._boundingRadius, 1000);
    const zNear =
        Math.max(this._distance - safeSize * kNearFarFactor, kMinZNear);
    let zFar = this._distance + safeSize * kNearFarFactor;
    if (zFar < zNear + 100) {
      zFar = zNear + kZFarSafetyMargin;
    }
    this._camera.near = zNear;
    this._camera.far = zFar;
    this._camera.updateProjectionMatrix();

    // Inverse of the rotation quaternion maps camera-local → world
    const qInv = this._rotation.clone().invert();

    // Camera position in world: qInv * (panX, panY, distance) + sceneCenter
    const pos = new THREE.Vector3(this._panX, this._panY, this._distance);
    pos.applyQuaternion(qInv);
    this._camera.position.copy(this._sceneCenter).add(pos);

    // Camera up: qInv * (0, 1, 0)
    this._camera.up.set(0, 1, 0).applyQuaternion(qInv);

    // Look-at target: sceneCenter + qInv * (panX, panY, 0)
    const target = new THREE.Vector3(this._panX, this._panY, 0);
    target.applyQuaternion(qInv);
    target.add(this._sceneCenter);
    this._camera.lookAt(target);

    this.render();
  }

  // ─── Lifecycle ─────────────────────────────────────────────────────

  onOpen() {
    if (this._destroyed)
      return;
    this.onResize();
    if (this._chipletMeshes.length === 0 && !this._loading) {
      this.loadData();
    }
  }

  onDestroy() {
    if (this._destroyed)
      return;
    this._destroyed = true;
    this._loading = false;

    this.clearHighlightDRC();
    this._lastSceneData = null;

    if (this._themeObserver) {
      this._themeObserver.disconnect();
      this._themeObserver = null;
    }

    if (this._designGroup) {
      this._clearScene();
    }

    if (this._edgeMaterial) {
      this._edgeMaterial.dispose();
      this._edgeMaterial = null;
    }

    if (this._onMouseMove) {
      window.removeEventListener('mousemove', this._onMouseMove);
      this._onMouseMove = null;
    }
    if (this._onMouseUp) {
      window.removeEventListener('mouseup', this._onMouseUp);
      this._onMouseUp = null;
    }
    if (this._renderer) {
      this._renderer.dispose();
      this._renderer = null;
    }

    if (this._app.threeDViewerWidget === this) {
      this._app.threeDViewerWidget = null;
    }
  }

  _fitCameraDistance() {
    const b = this._sceneBounds;
    const tanVertical = Math.tan(this._camera.fov * DEG2RAD / 2) /
                        this._camera.zoom;
    const tanHorizontal = tanVertical * this._camera.aspect;
    const corner = new THREE.Vector3();
    let distance = 0;
    // In camera-aligned coordinates a corner is at depth distance - z.
    // Solve both perspective inequalities for every corner, including the
    // near-plane clearance, instead of approximating the stack as a sphere.
    for (const x of [b.minX, b.maxX]) {
      for (const y of [b.minY, b.maxY]) {
        for (const z of [b.minZ, b.maxZ]) {
          corner.set(x, y, z).sub(this._sceneCenter)
                .applyQuaternion(this._rotation);
          distance = Math.max(distance, corner.z + Math.max(
              Math.abs(corner.x) * kFitPadding / tanHorizontal,
              Math.abs(corner.y) * kFitPadding / tanVertical,
              kMinZNear * kFitPadding));
        }
      }
    }
    return distance;
  }

  // Set distance, rotation (pitch -45°, yaw +45°) and pan to defaults.
  // Caller is responsible for calling _updateCamera() afterward.
  _setInitialCameraState() {
    const pitch = new THREE.Quaternion().setFromAxisAngle(
        new THREE.Vector3(1, 0, 0), -45 * DEG2RAD);
    const yaw = new THREE.Quaternion().setFromAxisAngle(
        new THREE.Vector3(0, 0, 1), 45 * DEG2RAD);
    this._rotation = pitch.multiply(yaw);

    this._panX = 0;
    this._panY = 0;
    this._distance = this._fitCameraDistance();
  }

  resetCamera() {
    if (!this._sceneBounds)
      return;
    this._setInitialCameraState();
    this._updateCamera();
  }

  onResize() {
    if (this._destroyed)
      return;
    // Read size from the canvas container — the Golden Layout container
    // includes the toolbar, which we must subtract.
    const rect = this._canvasContainer.getBoundingClientRect();
    const width = rect.width;
    const height = rect.height;
    if (width === 0 || height === 0)
      return;

    const previousFit = this._sceneBounds ? this._fitCameraDistance() : null;
    this._camera.aspect = width / height;
    this._camera.updateProjectionMatrix();
    this._renderer.setSize(width, height);
    if (previousFit !== null) {
      // Preserve the user's zoom relative to a fitted view, plus their
      // rotation and pan. A fitted landscape view stays fitted in portrait.
      this._distance *= this._fitCameraDistance() / previousFit;
      this._updateCamera();
    } else {
      this.render();
    }
  }

  render() {
    if (this._destroyed)
      return;
    if (this._renderer && this._scene && this._camera) {
      this._renderer.render(this._scene, this._camera);
    }
  }

  // Read CSS custom properties and apply them to the THREE scene.
  _applyTheme() {
    const colors = getThemeColors();
    const bg = colors.bgMap || '#000000';
    this._scene.background = new THREE.Color(bg);
  }

  // ─── Data Loading ──────────────────────────────────────────────────

  async loadData() {
    if (this._loading || this._destroyed)
      return;
    this._loading = true;

    for (const sel of ['.three-d-error', '.three-d-info']) {
      const prev = this._element.querySelector(sel);
      if (prev)
        prev.remove();
    }

    try {
      await this._app.websocketManager.readyPromise;
      const data =
          await this._app.websocketManager.request({type : 'get_3d_data'});
      if (this._destroyed)
        return;
      if (data && data.error) {
        this._showError(data.error);
        return;
      }
      if (data && data.info) {
        this._showInfo(data.info);
        return;
      }
      this.buildScene(data);
    } catch (err) {
      if (this._destroyed)
        return;
      console.error('Failed to load 3D data:', err);
      this._showError(err.message || String(err));
    } finally {
      this._loading = false;
    }
  }

  _showOverlay(className, text, color) {
    const div = document.createElement('div');
    div.className = className;
    div.style.cssText =
        'position:absolute;top:50%;left:50%;transform:translate(-50%,-50%);' +
        'font-family:monospace;text-align:center;';
    div.style.color = color;
    div.textContent = text;
    this._element.appendChild(div);
  }

  _showError(message) {
    this._showOverlay('three-d-error', 'Failed to load 3D data: ' + message,
                      'var(--error)');
  }

  _showInfo(message) {
    this._showOverlay('three-d-info', message, 'var(--fg-muted, #888)');
  }

  _showWebGLUnavailable(err) {
    const div = document.createElement('div');
    div.className = 'three-d-error';
    div.style.cssText =
        'position:absolute;top:50%;left:50%;transform:translate(-50%,-50%);' +
        'font-family:monospace;text-align:center;max-width:80%;' +
        'color:var(--error);';
    const detail = err && err.message ? err.message : String(err || '');
    div.innerHTML =
        '<div style="font-size:1.1em;margin-bottom:0.5em;">' +
        '3D viewer unavailable: WebGL context could not be created.</div>' +
        '<div style="color:var(--fg-muted, #888);font-size:0.9em;' +
        'text-align:left;display:inline-block;">' +
        'In Chrome, open <code>chrome://flags/#ignore-gpu-blocklist</code> ' +
        'and set <b>Override software rendering list</b> to <b>Enabled</b>, ' +
        'then relaunch the browser.<br>' +
        'Otherwise enable hardware acceleration or try a different browser. ' +
        'See <code>chrome://gpu</code> for details.</div>' +
        (detail ? '<div style="color:var(--fg-muted, #888);font-size:0.8em;' +
                  'margin-top:0.5em;">' + detail + '</div>'
                : '');
    this._element.appendChild(div);
  }

  // ─── Scene Construction ────────────────────────────────────────────

  buildScene(data) {
    if (this._destroyed)
      return;
    this._lastSceneData = data;
    this._clearScene();
    this._removeDrcMeshes();

    if (!data || !data.chiplets || data.chiplets.length === 0)
      return;

    const dbu = this._app.getDbuPerMicron();
    const bounds = this._buildChiplets(data.chiplets, dbu);
    this._buildInterconnects(data, dbu);
    this._updateInterconnectVisibility();
    if (bounds.minX === Infinity)
      return;

    this._buildGrid(bounds);
    this._setSceneBoundsAndCenter(bounds);
    this._setInitialCameraState();
    this._updateCamera();
    // DRC markers take their Z from the chiplets, so they are placed again.
    if (this._drcViolations)
      this._buildDrcMeshes(this._drcViolations);
  }

  _clearScene() {
    this._chipletMeshes = [];
    this._interconnectMeshes = null;
    while (this._designGroup.children.length > 0) {
      const child = this._designGroup.children[0];
      this._designGroup.remove(child);
      if (child.isInstancedMesh) child.dispose();
      if (child.geometry)
        child.geometry.dispose();
      if (child.material && !child.material._shared)
        child.material.dispose();
    }
    this._hideTooltip();
  }

  _buildChiplets(chiplets, dbu) {
    const bounds = {
      minX : Infinity,
      minY : Infinity,
      minZ : Infinity,
      maxX : -Infinity,
      maxY : -Infinity,
      maxZ : -Infinity
    };

    if (!this._edgeMaterial) {
      this._edgeMaterial =
          new THREE.LineBasicMaterial({color : 0x000000, linewidth : 1});
      this._edgeMaterial._shared = true;
    }

    // Separate chiplets that share the same Z and overlap in XY by stacking
    // them in slots. See computeZOffsetSlots(). When app.useTrueZ is on, skip
    // the offset so chiplets render at their actual Z (may overlap).
    const zOffsets = this._app.useTrueZ
        ? new Array(chiplets.length).fill(0)
        : computeZOffsetSlots(chiplets);

    chiplets.forEach((chiplet, idx) => {
      const width = chiplet.width / dbu;
      const height = chiplet.height / dbu;
      const depth = (chiplet.thickness / dbu) * kZScale;

      const colorHex = CHIPLET_PALETTE[idx % CHIPLET_PALETTE.length];
      const material = new THREE.MeshPhongMaterial({
        color : colorHex,
        transparent : false,
        opacity : 1.0,
        side : THREE.DoubleSide,
        shininess : 40,
      });

      const geometry = new THREE.BoxGeometry(width, height, depth);
      const mesh = new THREE.Mesh(geometry, material);

      const cx = (chiplet.x / dbu) + width / 2;
      const cy = (chiplet.y / dbu) + height / 2;
      const stackGap = depth * kStackGapFactor;
      const stackOffset = zOffsets[idx] * (depth + stackGap);
      const cz = ((chiplet.z / dbu) * kZScale) + depth / 2 + stackOffset;

      mesh.position.set(cx, cy, cz);
      this._designGroup.add(mesh);
      this._chipletMeshes.push(
          {mesh, data : chiplet, color : colorHex, stackOffset});

      const edges = new THREE.EdgesGeometry(geometry);
      const line = new THREE.LineSegments(edges, this._edgeMaterial);
      line.position.set(cx, cy, cz);
      this._designGroup.add(line);

      bounds.minX = Math.min(bounds.minX, chiplet.x / dbu);
      bounds.minY = Math.min(bounds.minY, chiplet.y / dbu);
      bounds.minZ = Math.min(bounds.minZ, cz - depth / 2);
      bounds.maxX = Math.max(bounds.maxX, (chiplet.x / dbu) + width);
      bounds.maxY = Math.max(bounds.maxY, (chiplet.y / dbu) + height);
      bounds.maxZ = Math.max(bounds.maxZ, cz + depth / 2);
    });

    return bounds;
  }

  _buildInterconnects(data, dbu) {
    this._interconnectMeshes = createInterconnectMeshes(
        data, this._chipletMeshes.map((m) => m.stackOffset), dbu, kZScale,
        THREE);
    for (const mesh of Object.values(this._interconnectMeshes)) {
      if (mesh) this._designGroup.add(mesh);
    }
  }

  _updateInterconnectVisibility() {
    const {bumps, links} = this._interconnectMeshes || {};
    if (bumps) bumps.visible = this._showBumps;
    if (links) links.visible = this._showLinks;
    for (const {mesh} of this._chipletMeshes || []) {
      mesh.visible = this._showChipBodies;
    }
  }

  _buildGrid(bounds) {
    const sizeX = bounds.maxX - bounds.minX;
    const sizeY = bounds.maxY - bounds.minY;
    const gridSize = Math.max(sizeX, sizeY) * 1.4;
    const gridDivisions = 10;
    const gridHelper =
        new THREE.GridHelper(gridSize, gridDivisions, 0x888888, 0x444444);
    gridHelper.rotation.x = Math.PI / 2;
    gridHelper.position.set((bounds.minX + bounds.maxX) / 2,
                            (bounds.minY + bounds.maxY) / 2, bounds.minZ - 1);
    this._designGroup.add(gridHelper);
  }

  _setSceneBoundsAndCenter(bounds) {
    this._sceneBounds = bounds;

    const dx = bounds.maxX - bounds.minX;
    const dy = bounds.maxY - bounds.minY;
    const dz = bounds.maxZ - bounds.minZ;
    this._boundingRadius = Math.sqrt(dx * dx + dy * dy + dz * dz) / 2;

    this._sceneCenter.set((bounds.minX + bounds.maxX) / 2,
                          (bounds.minY + bounds.maxY) / 2,
                          (bounds.minZ + bounds.maxZ) / 2);
  }

  // ─── DRC Highlighting ──────────────────────────────────────────────

  // Given a DRC point (z, cx, cy) in DBU, return the extra Z displacement
  // applied to the chiplet it belongs to (due to stacking in buildScene), so
  // that highlights land on the rendered chiplet, not its nominal z.
  _stackOffsetForPoint(z, cx, cy) {
    for (const {data: chiplet, stackOffset} of this._chipletMeshes) {
      if (z !== chiplet.z) continue;
      if (cx < chiplet.x || cx > chiplet.x + chiplet.width) continue;
      if (cy < chiplet.y || cy > chiplet.y + chiplet.height) continue;
      return stackOffset;
    }
    return 0;
  }

  clearHighlightDRC() {
    this._drcViolations = null;
    this._removeDrcMeshes();
  }

  _removeDrcMeshes() {
    if (this._drcBlinkInterval) {
      clearInterval(this._drcBlinkInterval);
      this._drcBlinkInterval = null;
    }
    if (this._drcMeshGroup) {
      this._scene.remove(this._drcMeshGroup);
      this._drcMeshGroup.children.forEach(child => {
        if (child.geometry)
          child.geometry.dispose();
      });
      if (this._drcMaterial) {
        this._drcMaterial.dispose();
        this._drcMaterial = null;
      }
      if (this._drcHitboxMaterial) {
        this._drcHitboxMaterial.dispose();
        this._drcHitboxMaterial = null;
      }
      // InstancedMesh shares one BoxGeometry across all hitboxes; the
      // forEach above already disposed it (via the InstancedMesh.geometry
      // entry).  Drop the references so a stale pick can't reach freed
      // data.
      this._drcHitboxMesh = null;
      this._drcHitboxMarkerKeys = null;
      this._drcMeshGroup = null;
      this.render();
    }
  }

  // The DRC widget calls this on every reload; the same markers keep their
  // meshes, so a reload neither rebuilds nor blinks them.
  highlightDRC(violations) {
    if (this._destroyed)
      return;
    if (!violations || violations.length === 0) {
      this.clearHighlightDRC();
      return;
    }
    const unchanged = this._drcMeshGroup
                      && sameDrcMarkers(violations, this._drcViolations);
    this._drcViolations = violations;
    // With no chiplets to sit on, as before the 3D data loads or in a 2D
    // design, buildScene() draws them once there are.
    if (unchanged || this._chipletMeshes.length === 0)
      return;
    this._buildDrcMeshes(violations);
    this._startDrcBlink();
  }

  _buildDrcMeshes(violations) {
    this._removeDrcMeshes();
    const dbu = this._app.getDbuPerMicron();

    let zMin = 0;
    let zMax = (10000 / dbu) * kZScale;
    if (this._sceneBounds && this._sceneBounds.minZ !== Infinity) {
      zMin = this._sceneBounds.minZ;
      zMax = this._sceneBounds.maxZ;
    }
    zMin -= 1;
    zMax += 1;
    const depth = Math.max(zMax - zMin, 1);

    this._drcMeshGroup = new THREE.Group();

    this._drcMaterial = new THREE.LineBasicMaterial({
      color : 0xffff00,
      transparent : true,
      opacity : 1.0,
      depthTest : false,
      depthWrite : false
    });

    this._drcHitboxMaterial = new THREE.MeshBasicMaterial({
      transparent : true,
      opacity : 0,
      depthWrite : false,
    });

    // Two-pass: gather every rect first so we know how many InstancedMesh
    // slots to allocate.  Hitboxes go into one InstancedMesh (single draw
    // call, single shared geometry) keyed by instanceId → markerKey; edges
    // stay as per-rect LineSegments because Three.js has no line-instancing
    // primitive that preserves edge crispness under non-uniform scaling.
    const entries = [];
    for (const violation of violations) {
      for (const rect of drcRects(violation)) {
        const [x1, y1, x2, y2, z1, z2] = rect;
        const width = Math.max((x2 - x1) / dbu, 0.001);
        const height = Math.max((y2 - y1) / dbu, 0.001);
        let currentZMin = zMin;
        let currentDepth = depth;
        let czOffset = 0;
        if (rect.length >= 6 && z1 !== undefined && z2 !== undefined) {
          currentZMin = (z1 / dbu) * kZScale;
          const z2Scaled = (z2 / dbu) * kZScale;
          currentDepth = Math.max(z2Scaled - currentZMin, 0.001);
          czOffset =
              this._stackOffsetForPoint(z1, (x1 + x2) / 2, (y1 + y2) / 2);
        }
        const cx = (x1 / dbu) + width / 2;
        const cy = (y1 / dbu) + height / 2;
        const cz = currentZMin + currentDepth / 2 + czOffset;
        entries.push({
          cx, cy, cz, width, height, depth: currentDepth,
          markerKey: violation.key,
        });
      }
    }

    if (entries.length > 0) {
      // Shared unit box; per-instance non-uniform scale + position encoded
      // in matrix.  Disposed via the children.forEach() in _removeDrcMeshes.
      const unitBox = new THREE.BoxGeometry(1, 1, 1);
      this._drcHitboxMesh = new THREE.InstancedMesh(
          unitBox, this._drcHitboxMaterial, entries.length);
      this._drcHitboxMarkerKeys = new Array(entries.length);
      const scratch = new THREE.Matrix4();
      const scale = new THREE.Vector3();
      const pos = new THREE.Vector3();
      const quat = new THREE.Quaternion();
      entries.forEach((e, i) => {
        pos.set(e.cx, e.cy, e.cz);
        scale.set(e.width, e.height, e.depth);
        scratch.compose(pos, quat, scale);
        this._drcHitboxMesh.setMatrixAt(i, scratch);
        this._drcHitboxMarkerKeys[i] = e.markerKey;

        // Edges still rendered per-rect (see comment above).
        const boxGeometry
            = new THREE.BoxGeometry(e.width, e.height, e.depth);
        const edgesGeometry = new THREE.EdgesGeometry(boxGeometry);
        boxGeometry.dispose();
        const line
            = new THREE.LineSegments(edgesGeometry, this._drcMaterial);
        line.position.set(e.cx, e.cy, e.cz);
        line.renderOrder = 999;
        this._drcMeshGroup.add(line);
      });
      this._drcHitboxMesh.instanceMatrix.needsUpdate = true;
      this._drcMeshGroup.add(this._drcHitboxMesh);
    }

    this._drcMeshGroup.renderOrder = 999;
    this._scene.add(this._drcMeshGroup);
    this.render();
  }

  _startDrcBlink() {
    let visible = true;
    let toggles = 0;
    this._drcBlinkInterval = setInterval(() => {
      if (!this._drcMeshGroup || !this._drcMaterial)
        return;
      toggles += 1;
      if (toggles >= kDrcBlinkToggles) {
        this._drcMaterial.opacity = 1.0;
        this.render();
        clearInterval(this._drcBlinkInterval);
        this._drcBlinkInterval = null;
        return;
      }
      visible = !visible;
      this._drcMaterial.opacity = visible ? 1.0 : 0.2;
      this.render();
    }, kDrcBlinkIntervalMs);
  }

  refreshSceneForOptions() {
    if (this._destroyed)
      return;
    if (this._lastSceneData) {
      this.buildScene(this._lastSceneData);
    }
  }
}
