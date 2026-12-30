// 页头加载：在首帧前解析外观、语言和布局，不依赖设备接口
/**
 * 初始化网页偏好并管理不改变控件状态的翻译绑定
 * @return {Object} 当前页面的偏好与翻译接口
 */
const UI = (() => {
  const root = document.documentElement
  const dark = matchMedia('(prefers-color-scheme: dark)')
  const wideLayout = matchMedia('(min-width:1200px)'), compactLayout = matchMedia('(min-width:960px)')
  const themeKey = 'bmcu-theme', langKey = 'bmcu-language', layoutKey = 'bmcu-layout'
  const themeModes = ['auto', 'light', 'dark'], langModes = ['auto', 'zh-CN', 'en']
  const layoutModes = ['auto', 'horizontal', 'vertical']
  const sources = new WeakMap()
  const attributes = ['title', 'aria-label', 'placeholder', 'label', 'alt']
  let dictionary = new Map(), patterns = [], language

  /**
   * 读取浏览器偏好，存储不可用或值非法时使用指定默认模式
   * @param {string} key 存储键
   * @param {string[]} modes 允许的选项
   * @param {string} fallback 存储不可用或值非法时的默认模式
   * @return {string} 已保存的选项或默认模式
   */
  const readMode = (key, modes, fallback = 'auto') => {
    try {
      const value = localStorage.getItem(key)
      if (modes.includes(value)) return value
    } catch (error) {
      // 禁用浏览器存储时仍可在本页切换
    }
    return fallback
  }
  let themeMode = readMode(themeKey, themeModes), languageMode = readMode(langKey, langModes, 'zh-CN')
  let layoutMode = readMode(layoutKey, layoutModes)

  /**
   * 保存手动选择，恢复自动模式时删除浏览器覆盖值
   * @param {string} key 存储键
   * @param {string} value 当前选项
   */
  const saveMode = (key, value) => {
    try {
      if (value === 'auto') localStorage.removeItem(key)
      else localStorage.setItem(key, value)
    } catch (error) {
      // 本页中的选择仍然生效
    }
  }

  /**
   * 解析浏览器的首选语言列表，没有中英文匹配时使用简体中文
   * @return {string} en 或 zh-CN
   */
  const systemLanguage = () => {
    for (const candidate of navigator.languages?.length ? navigator.languages : [navigator.language || '']) {
      const base = candidate.toLowerCase().split('-')[0]
      if (base === 'zh') return 'zh-CN'
      if (base === 'en') return 'en'
    }
    return 'zh-CN'
  }

  /**
   * 匹配中文原文或参数化模板，只有显式标记的嵌套文案参数参与翻译
   * @param {string} source 中文原文
   * @return {string|undefined} 英文译文，不识别时返回 undefined
   */
  const lookup = source => {
    const key = source.trim()
    if (!/[\u3400-\u9fff]/.test(key)) return undefined
    const exact = dictionary.get(key) ?? dictionary.get(key.replace(/\s+/g, ' '))
    if (exact !== undefined) return exact
    for (const [regex, template, joinOnly] of patterns) {
      const match = regex.exec(key)
      if (!match) continue
      let changed = false
      const result = template.replace(/\{(!?)(\d+)\}/g, (_, nested, index) => {
        const value = match[Number(index) + 1]
        const translated = nested ? lookup(value) : undefined
        if (translated !== undefined) changed = true
        return translated ?? value
      })
      if (!joinOnly || changed) return result
    }
    return undefined
  }

  /**
   * 翻译显示文案，无译文时保留原文和节点边缘的空白
   * @param {string} source 原文
   * @return {string} 当前语言文案
   */
  const text = source => {
    if (language !== 'en') return source
    const translated = lookup(source)
    return translated === undefined ? source : source.match(/^\s*/)[0] + translated + source.match(/\s*$/)[0]
  }

  /**
   * 绑定文本节点或可读属性，以便切换语言时原位刷新
   * @param {Node} node 文本节点或元素
   * @param {string} key data 表示文本节点，其余为属性名
   * @param {string} source 原文
   */
  const bind = (node, key, source) => {
    let record = sources.get(node)
    if (!record) sources.set(node, record = Object.create(null))
    const current = key === 'data' ? node.data : node.getAttribute(key)
    const prior = record[key]
    if (prior?.source === source && prior.language === language && prior.value === current) return
    const value = text(source)
    record[key] = {source, language, value}
    if (key === 'data') {
      if (node.data !== value) node.data = value
    } else if (node.getAttribute(key) !== value) node.setAttribute(key, value)
  }

  /**
   * 设置需要本地化的纯文本，不重建控件，不接收 HTML
   * @param {Element} element 显示节点，不可包含需保留的子控件
   * @param {*} value 原始显示文本
   */
  const setText = (element, value) => {
    const source = value == null ? '' : String(value)
    let node = element.firstChild
    if (node?.nodeType !== Node.TEXT_NODE || node.nextSibling) {
      node = document.createTextNode('')
      element.replaceChildren(node)
    }
    bind(node, 'data', source)
  }

  /**
   * 设置需要本地化的可读属性，供动态标题和提示使用
   * @param {Element} element 显示节点
   * @param {string} key 属性名
   * @param {*} value 属性原文
   */
  const setAttr = (element, key, value) => bind(element, key, String(value ?? ''))

  /**
   * 绑定可信静态模板中的文案，或按绑定记录恢复已出现的界面文案
   * @param {Node} node 根节点
   * @param {boolean} collect 是否加入新模板文案
   */
  const visit = (node, collect) => {
    if (node.nodeType === Node.ELEMENT_NODE && node.matches('script,style,[data-ui-raw]')) return
    const record = sources.get(node)
    if (record) for (const [key, item] of Object.entries(record)) bind(node, key, item.source)
    if (collect) {
      if (node.nodeType === Node.TEXT_NODE && !record && lookup(node.data) !== undefined) bind(node, 'data', node.data)
      if (node.nodeType === Node.ELEMENT_NODE) for (const key of attributes) {
        const source = node.getAttribute(key)
        if (source && !record?.[key] && lookup(source) !== undefined) bind(node, key, source)
      }
    }
    if (node.nodeType === Node.ELEMENT_NODE && node.hasAttribute('data-ui-raw-content')) return
    for (let child = node.firstChild; child; child = child.nextSibling) visit(child, collect)
  }

  /**
   * 注册翻译词典和占位符模板，然后绑定当前页面的静态文案
   * @param {Object<string,string>} messages 中文原文到英文的映射
   * @param {Object<string,string>} templates 使用顺序占位符 {0}、{1} 的动态文案映射
   */
  const init = (messages, templates = {}) => {
    dictionary = new Map(Object.entries(messages))
    patterns = Object.entries(templates).map(([source, translated]) => {
      const escaped = source.split(/\{\d+\}/).map(part => part.replace(/[.*+?^${}()|[\]\\]/g, '\\$&'))
      const joinOnly = /^[\s\p{P}\p{S}]*$/u.test(source.replace(/\{\d+\}/g, ''))
      return [new RegExp('^' + escaped.join('([\\s\\S]*?)') + '$'), translated, joinOnly]
    })
    visit(root, true)
  }

  /**
   * 应用有效主题，同步浏览器栏配色和已加载界面
   */
  const applyTheme = () => {
    const theme = themeMode === 'auto' ? (dark.matches ? 'dark' : 'light') : themeMode
    if (root.dataset.theme === theme) return
    root.dataset.theme = theme
    document.querySelector('meta[name="theme-color"]').content = theme === 'dark' ? '#12141a' : '#f5f7fb'
    window.dispatchEvent(new Event('bmcu-themechange'))
  }

  /**
   * 应用有效语言，只更新原有文本节点和属性，不触发设备请求
   */
  const applyLanguage = () => {
    const effective = languageMode === 'auto' ? systemLanguage() : languageMode
    if (language === effective) return
    language = effective
    root.lang = effective
    if (document.body) visit(root, false)
    window.dispatchEvent(new Event('bmcu-languagechange'))
  }

  /**
   * 根据视口宽度和浏览器偏好应用布局；水平优先也会在窄窗口回退
   */
  const applyLayout = () => {
    const horizontal = layoutMode !== 'vertical' && (layoutMode === 'horizontal' ? compactLayout.matches : wideLayout.matches)
    root.dataset.layout = horizontal ? 'horizontal' : 'vertical'
    window.dispatchEvent(new Event('bmcu-layoutchange'))
  }

  /**
   * 切换外观偏好并保存到浏览器
   * @param {string} mode auto、light 或 dark
   */
  const setTheme = mode => {
    if (!themeModes.includes(mode)) return
    themeMode = mode
    saveMode(themeKey, mode)
    applyTheme()
  }

  /**
   * 切换语言偏好并保存到浏览器
   * @param {string} mode auto、zh-CN 或 en
   */
  const setLanguage = mode => {
    if (!langModes.includes(mode)) return
    languageMode = mode
    saveMode(langKey, mode)
    applyLanguage()
  }

  /**
   * 切换布局偏好并保存到当前浏览器
   * @param {string} mode auto、horizontal 或 vertical
   */
  const setLayout = mode => {
    if (!layoutModes.includes(mode)) return
    layoutMode = mode
    saveMode(layoutKey, mode)
    applyLayout()
  }

  /**
   * 插入可信 HTML 并绑定其中的文案；调用方仍须先转义外部数据
   * @param {Element} element 目标节点
   * @param {string} html 可信模板
   */
  const setHtml = (element, html) => {
    element.innerHTML = html
    visit(element, true)
  }

  /**
   * 创建可本地化的选项，始终显式保留提交值
   * @param {string} label 选项原文
   * @param {string|number} value 选项提交值
   * @return {HTMLOptionElement} 已绑定文案的选项
   */
  const option = (label, value) => {
    const node = new Option(label, value)
    setText(node, label)
    return node
  }

  /**
   * 读取显示文本的原文，供组合提示使用
   * @param {Element} element 目标节点
   * @return {string} 中文原文，未绑定时返回原文本
   */
  const source = element => sources.get(element.firstChild)?.data?.source ?? element.textContent

  /**
   * 读取可读属性的原文，供同步选项警告等提示使用
   * @param {Element|undefined} element 目标节点
   * @param {string} name 属性名
   * @return {string} 属性原文
   */
  const attributeSource = (element, name) => sources.get(element)?.[name]?.source ?? element?.getAttribute(name) ?? ''

  applyTheme()
  applyLanguage()
  applyLayout()
  dark.addEventListener('change', applyTheme)
  wideLayout.addEventListener('change', applyLayout)
  compactLayout.addEventListener('change', applyLayout)
  window.addEventListener('languagechange', applyLanguage)
  return {init, text, setText, setAttr, setHtml, option, source, attributeSource, setTheme, setLanguage, setLayout,
    get theme() { return root.dataset.theme }, get themeMode() { return themeMode }, get languageMode() { return languageMode },
    get layoutMode() { return layoutMode }, get wideLayout() { return wideLayout.matches },
    get horizontalLayout() { return root.dataset.layout === 'horizontal' }}
})()
