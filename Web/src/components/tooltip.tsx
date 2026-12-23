import * as React from "preact/compat"
import { createPortal } from 'preact/compat'
import { useState, useRef, useEffect, useCallback, useMemo, useLayoutEffect } from 'preact/hooks'
import { cn } from "@/lib/utils"
import { Dialog, DialogContent } from './dialog'
import { useIsMobile } from '@/hooks/use-mobile'

type TooltipSide = 'top' | 'bottom' | 'left' | 'right'

interface TooltipContextValue {
  open: boolean
  setOpen: (open: boolean) => void
  dialogOpen: boolean
  setDialogOpen: (open: boolean) => void
  triggerRef: React.RefObject<HTMLElement>
  contentRef: React.RefObject<HTMLDivElement>
  preferredSide: TooltipSide
  sideOffset: number
  isMobile: boolean
  mbEnhance: boolean
}

const TooltipContext = React.createContext<TooltipContextValue | null>(null)

function useTooltipContext() {
  const context = React.useContext(TooltipContext)
  if (!context) {
    throw new Error('Tooltip components must be used within a TooltipProvider')
  }
  return context
}

function Tooltip({
  delayDuration = 0,
  side: defaultSide = 'top',
  mbEnhance = false,
  children,
  ...props
}: React.ComponentProps<'div'> & { delayDuration?: number; side?: TooltipSide; mbEnhance?: boolean }) {
  const [open, setOpen] = useState(false)
  const [dialogOpen, setDialogOpen] = useState(false)
  const [sideOffset] = useState(0)
  const triggerRef = useRef<HTMLElement>(null)
  const contentRef = useRef<HTMLDivElement>(null)
  const timeoutRef = useRef<ReturnType<typeof setTimeout> | null>(null)
  const isMobile = useIsMobile()

  const handleOpenChange = useCallback((newOpen: boolean) => {
    if (timeoutRef.current) {
      clearTimeout(timeoutRef.current)
      timeoutRef.current = null
    }
    if (delayDuration > 0 && newOpen) {
      timeoutRef.current = setTimeout(() => {
        timeoutRef.current = null
        setOpen(true)
      }, delayDuration)
    } else {
      setOpen(newOpen)
    }
  }, [delayDuration])

  useEffect(() => () => {
    if (timeoutRef.current) clearTimeout(timeoutRef.current)
  }, [])

  const contextValue = useMemo<TooltipContextValue>(() => ({
    open,
    setOpen: handleOpenChange,
    dialogOpen,
    setDialogOpen,
    triggerRef,
    contentRef,
    preferredSide: defaultSide,
    sideOffset,
    isMobile,
    mbEnhance
  }), [open, handleOpenChange, dialogOpen, setDialogOpen, defaultSide, sideOffset, isMobile, mbEnhance])

  return (
    <TooltipContext.Provider value={contextValue}>
      {React.isValidElement(children) ? (React.cloneElement(children as React.ReactElement<any>, props)) : children}
    </TooltipContext.Provider>
  )
}

// Compatibility wrapper: keep export but no longer required. Can safely wrap or ignore.
function TooltipProvider({ children, ...props }: React.ComponentProps<'div'>) {
  return <div {...props}>{children}</div>
}

function TooltipTrigger({
  children,
  asChild = false,
  ...props
}: React.ComponentProps<'div'> & { asChild?: boolean }) {
  const { setOpen, setDialogOpen, isMobile, mbEnhance, triggerRef } = useTooltipContext()

  const handleMouseEnter = () => {
    if (!isMobile || !mbEnhance) {
      setOpen(true)
    }
  }
  const handleMouseLeave = () => {
    if (!isMobile || !mbEnhance) {
      setOpen(false)
    }
  }
  const handleFocus = () => {
    if (!isMobile || !mbEnhance) {
      setOpen(true)
    }
  }
  const handleBlur = () => {
    if (!isMobile || !mbEnhance) {
      setOpen(false)
    }
  }
  const handleClick = () => {
    if (isMobile && mbEnhance) {
      setDialogOpen(true)
    }
  }

  if (asChild && React.isValidElement(children)) {
    const childProps = (children as React.ReactElement<any>).props || {}
    const { onMouseEnter, onMouseLeave, onFocus, onBlur, onClick, ...restProps } = props as any
    return React.cloneElement(children as React.ReactElement<any>, {
      ref: triggerRef,
      ...restProps,
      onMouseEnter: (e: any) => {
        childProps.onMouseEnter?.(e)
        onMouseEnter?.(e)
        handleMouseEnter()
      },
      onMouseLeave: (e: any) => {
        childProps.onMouseLeave?.(e)
        onMouseLeave?.(e)
        handleMouseLeave()
      },
      onFocus: (e: any) => {
        childProps.onFocus?.(e)
        onFocus?.(e)
        handleFocus()
      },
      onBlur: (e: any) => {
        childProps.onBlur?.(e)
        onBlur?.(e)
        handleBlur()
      },
      onClick: (e: any) => {
        childProps.onClick?.(e)
        onClick?.(e)
        handleClick()
      },
    })
  }

  return (
    <div
      className="relative flex items-center justify-center"
      ref={triggerRef as React.Ref<HTMLDivElement>}
      onMouseEnter={handleMouseEnter}
      onMouseLeave={handleMouseLeave}
      onFocus={handleFocus}
      onBlur={handleBlur}
      onClick={handleClick}
      {...props}
    >
      {children}
    </div>
  )
}

interface TooltipCoords {
  x: number
  y: number
  side: TooltipSide
  arrowOffset: number
  ready: boolean
}

const GAP = 10
const VIEWPORT_MARGIN = 8
const ARROW_EDGE_PAD = 12

function TooltipContent({
  className,
  sideOffset = 0,
  children,
  ...props
}: React.ComponentProps<'div'> & { sideOffset?: number }) {
  const { open, dialogOpen, setDialogOpen, triggerRef, contentRef, preferredSide, isMobile, mbEnhance } = useTooltipContext()
  const [coords, setCoords] = useState<TooltipCoords>({
    x: 0,
    y: 0,
    side: preferredSide,
    arrowOffset: 0,
    ready: false,
  })
  const [arrowColor, setArrowColor] = useState<string>('rgba(0,0,0,0.9)')

  // All hooks must run unconditionally on every render (never after an early return),
  // otherwise Preact preserves stale hook args across open -> close -> scroll -> reopen cycles.
  const updatePosition = useCallback(() => {
    const triggerElement = triggerRef.current
    const contentElement = contentRef.current

    if (!(triggerElement instanceof Element) || !(contentElement instanceof HTMLElement)) {
      return
    }

    const triggerRect = triggerElement.getBoundingClientRect()
    const contentRect = contentElement.getBoundingClientRect()
    // Use offsetWidth/offsetHeight so CSS enter-scale animations do not skew size measurements.
    const contentW = contentElement.offsetWidth || contentRect.width
    const contentH = contentElement.offsetHeight || contentRect.height

    const spaceAbove = triggerRect.top
    const spaceBelow = window.innerHeight - triggerRect.bottom
    const spaceLeft = triggerRect.left
    const spaceRight = window.innerWidth - triggerRect.right

    const needY = contentH + sideOffset + GAP + VIEWPORT_MARGIN
    const needX = contentW + sideOffset + GAP + VIEWPORT_MARGIN

    let resolvedSide: TooltipSide = preferredSide

    // Prefer caller's requested side; auto-flip only when viewport space is insufficient.
    if (preferredSide === 'top' && spaceAbove >= needY) {
      resolvedSide = 'top'
    } else if (preferredSide === 'bottom' && spaceBelow >= needY) {
      resolvedSide = 'bottom'
    } else if (preferredSide === 'left' && spaceLeft >= needX) {
      resolvedSide = 'left'
    } else if (preferredSide === 'right' && spaceRight >= needX) {
      resolvedSide = 'right'
    } else if (spaceBelow >= needY && spaceBelow >= spaceAbove) {
      resolvedSide = 'bottom'
    } else if (spaceAbove >= needY) {
      resolvedSide = 'top'
    } else if (spaceRight >= needX && spaceRight >= spaceLeft) {
      resolvedSide = 'right'
    } else if (spaceLeft >= needX) {
      resolvedSide = 'left'
    } else {
      resolvedSide = spaceBelow >= spaceAbove ? 'bottom' : 'top'
    }

    const triggerCenterX = triggerRect.left + triggerRect.width / 2
    const triggerCenterY = triggerRect.top + triggerRect.height / 2

    let x = 0
    let y = 0
    if (resolvedSide === 'top') {
      x = triggerCenterX - contentW / 2
      y = triggerRect.top - contentH - sideOffset - GAP
    } else if (resolvedSide === 'bottom') {
      x = triggerCenterX - contentW / 2
      y = triggerRect.bottom + sideOffset + GAP
    } else if (resolvedSide === 'left') {
      x = triggerRect.left - contentW - sideOffset - GAP
      y = triggerCenterY - contentH / 2
    } else {
      x = triggerRect.right + sideOffset + GAP
      y = triggerCenterY - contentH / 2
    }

    x = Math.max(VIEWPORT_MARGIN, Math.min(x, window.innerWidth - contentW - VIEWPORT_MARGIN))
    y = Math.max(VIEWPORT_MARGIN, Math.min(y, window.innerHeight - contentH - VIEWPORT_MARGIN))

    let arrowOffset = 0
    if (resolvedSide === 'top' || resolvedSide === 'bottom') {
      const maxPad = Math.max(ARROW_EDGE_PAD, contentW - ARROW_EDGE_PAD)
      arrowOffset = Math.max(ARROW_EDGE_PAD, Math.min(triggerCenterX - x, maxPad))
    } else {
      const maxPad = Math.max(ARROW_EDGE_PAD, contentH - ARROW_EDGE_PAD)
      arrowOffset = Math.max(ARROW_EDGE_PAD, Math.min(triggerCenterY - y, maxPad))
    }

    const roundedX = Math.round(x)
    const roundedY = Math.round(y)
    const roundedArrow = Math.round(arrowOffset)

    setCoords(prev => {
      if (
        prev.ready
        && prev.x === roundedX
        && prev.y === roundedY
        && prev.side === resolvedSide
        && prev.arrowOffset === roundedArrow
      ) {
        return prev
      }
      return {
        x: roundedX,
        y: roundedY,
        side: resolvedSide,
        arrowOffset: roundedArrow,
        ready: true,
      }
    })

    // Sync arrow color to Tooltip background color
    const bg = window.getComputedStyle(contentElement).backgroundColor
    if (bg) {
      setArrowColor(prev => (prev === bg ? prev : bg))
    }
  }, [triggerRef, contentRef, sideOffset, preferredSide])

  // Measure immediately on open before paint; reset ready flag on close so reopening never flashes stale coords.
  useLayoutEffect(() => {
    if (!open) {
      setCoords(prev => (prev.ready ? { ...prev, ready: false } : prev))
      return
    }
    updatePosition()
  }, [open, updatePosition])

  useEffect(() => {
    if (!open) return undefined

    const rafId = requestAnimationFrame(() => {
      updatePosition()
    })

    // Use capture=true on scroll so scrolling ANY ancestor overflow container (vertical or horizontal) updates position.
    window.addEventListener('scroll', updatePosition, { capture: true, passive: true })
    window.addEventListener('resize', updatePosition, { passive: true })

    return () => {
      cancelAnimationFrame(rafId)
      window.removeEventListener('scroll', updatePosition, true)
      window.removeEventListener('resize', updatePosition)
    }
  }, [open, updatePosition])

  // mobile display Dialog
  if (isMobile && mbEnhance && dialogOpen) {
    return (
      <Dialog open={dialogOpen} onOpenChange={setDialogOpen}>
        <DialogContent className="max-w-md" showCloseButton>
          <div className="text-sm pt-8">{children}</div>
        </DialogContent>
      </Dialog>
    )
  }

  // desktop display Tooltip
  if (!open) return null

  const content = (
    <div
      ref={contentRef}
      data-side={coords.side}
      className={cn(
        "fixed z-50 pointer-events-none bg-background-primary text-background-primary-foreground animate-in fade-in-0 zoom-in-95 data-[state=closed]:animate-out data-[state=closed]:fade-out-0 data-[state=closed]:zoom-out-95 data-[side=bottom]:slide-in-from-top-2 data-[side=left]:slide-in-from-right-2 data-[side=right]:slide-in-from-left-2 data-[side=top]:slide-in-from-bottom-2 w-fit origin-(--radix-tooltip-content-transform-origin) rounded-md px-3 py-1.5 text-xs text-balance",
        className
      )}
      style={{
        left: coords.x,
        top: coords.y,
        visibility: coords.ready ? 'visible' : 'hidden',
        transform: 'translate(0, 0)',
      }}
      role="tooltip"
      {...props}
    >
      {children}
      <div
        className="absolute w-0 h-0"
        style={{
          ...(coords.side === 'top' && {
            top: '100%',
            left: `${coords.arrowOffset}px`,
            transform: 'translateX(-50%) translateY(-2px)',
            borderLeft: '6px solid transparent',
            borderRight: '6px solid transparent',
            borderTop: `6px solid ${arrowColor}`,
          }),
          ...(coords.side === 'bottom' && {
            bottom: '100%',
            left: `${coords.arrowOffset}px`,
            transform: 'translateX(-50%) translateY(2px)',
            borderLeft: '6px solid transparent',
            borderRight: '6px solid transparent',
            borderBottom: `6px solid ${arrowColor}`,
          }),
          ...(coords.side === 'left' && {
            left: '100%',
            top: `${coords.arrowOffset}px`,
            transform: 'translateY(-50%) translateX(-2px)',
            borderTop: '6px solid transparent',
            borderBottom: '6px solid transparent',
            borderLeft: `6px solid ${arrowColor}`,
          }),
          ...(coords.side === 'right' && {
            right: '100%',
            top: `${coords.arrowOffset}px`,
            transform: 'translateY(-50%) translateX(2px)',
            borderTop: '6px solid transparent',
            borderBottom: '6px solid transparent',
            borderRight: `6px solid ${arrowColor}`,
          }),
        }}
      />
    </div>
  )

  // Render to body via portal to avoid being affected by ancestor transform
  return typeof document !== 'undefined' ? createPortal(content, document.body) : content
}

export { Tooltip, TooltipTrigger, TooltipContent, TooltipProvider }
