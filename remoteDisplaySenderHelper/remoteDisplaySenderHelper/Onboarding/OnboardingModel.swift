//
//  OnboardingModel.swift
//  remoteDisplaySenderHelper
//
//  Created by Taha Khetib on 30/11/2026.
//

import Foundation


enum OnboardingStep:Int {
    case welcome
    case network
    case display
    case flash
    case boot
    case done
}

@Observable
final class OnboardingModel {
    
    private(set) var currentStep: OnboardingStep = OnboardingStep.welcome
    
    func next(){
        let nextStep = OnboardingStep(rawValue: currentStep.rawValue+1)
        if let nextStep{
            currentStep = nextStep
        }
        
    }
    func back(){
        if (currentStep.rawValue > 0){
            currentStep = OnboardingStep(rawValue:currentStep.rawValue-1)!
        }
    }
}
