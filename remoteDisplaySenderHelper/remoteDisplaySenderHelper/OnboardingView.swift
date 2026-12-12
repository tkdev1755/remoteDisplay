//
//  OnboardingView.swift
//  remoteDisplaySenderHelper
//
//  Created by Taha Khetib on 30/11/2026.
//

import SwiftUI

struct OnboardingView: View {
    @State private var model = OnboardingModel()
    
    var body: some View {
        
        VStack{
            switch model.currentStep{
                case OnboardingStep.welcome: WelcomeView()
                case OnboardingStep.network : NetworkSetupView()
                case .display: DisplaySetupView()
                case .flash : FlashView()
                case .boot : BootView()
                case .done : DoneView()
            }
            Spacer()
            HStack(spacing: 4) {
                Button(action: model.back) {
                    HStack {
                        Text("Previous")
                    }
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 6)
                    .background(model.canGoBack() ? Color.blue : Color.gray.opacity(0.3))
                    .foregroundColor(Color.white)
                    .cornerRadius(6)
                    
                }
                .buttonStyle(.plain)
                .disabled(!model.canGoBack())
                Button(action: model.next ) {
                    HStack {
                        Text("Next")
                    }
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 6)
                    .background(model.canGoNext() ? Color.blue : Color.gray.opacity(0.3))
                    .foregroundColor(Color.white)
                    .cornerRadius(6)

                }
                .buttonStyle(.plain)
                .disabled(!model.canGoNext())
            }
        }
        
        
    }
}

#Preview {
    OnboardingView()
}
